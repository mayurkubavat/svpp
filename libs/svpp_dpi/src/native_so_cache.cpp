// =============================================================================
// svpp_dpi/src/native_so_cache.cpp — Content-Addressed Per-Template `.o` &
// Linked `.so`/`.dylib` Compilation Cache (BLAKE3-Enveloped Zstd CAS)
// =============================================================================

/// @file native_so_cache.cpp
/// @brief Content-addressed per-unit `.o` and linked `.dylib`/`.so` caching with
///        safe argument-vector execution, atomic publication, and self-healing.

#include "svpp/dpi/native_so_cache.hpp"

#include <fmt/format.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#include "svpp/cache/cas_store.hpp"

#ifdef _WIN32
#include <cstdio>
#include <process.h>
#else
#include <fcntl.h>
#include <spawn.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#ifdef __APPLE__
#include <crt_externs.h>
#else
extern char** environ;
#endif
#endif

namespace svpp::sim {
namespace {

using svpp::cache::Blake3Digest;
using svpp::cache::Blake3Stream;
using svpp::cache::CasStore;

constexpr std::string_view kNativeObjNs = "native_obj";
constexpr std::string_view kNativeSoNs = "native_so";
constexpr std::array<std::string_view, 4> kCompileFlags = {
    "-std=c++20", "-O2", "-ffp-contract=off", "-fPIC"};

#ifdef __APPLE__
constexpr std::array<std::string_view, 2> kLinkFlags = {"-dynamiclib", "-fPIC"};
constexpr std::string_view kHostOsTag = "darwin";
#elif defined(_WIN32)
constexpr std::array<std::string_view, 2> kLinkFlags = {"-shared", "-fPIC"};
constexpr std::string_view kHostOsTag = "windows";
#else
constexpr std::array<std::string_view, 2> kLinkFlags = {"-shared", "-fPIC"};
constexpr std::string_view kHostOsTag = "linux";
#endif

#if defined(__aarch64__) || defined(_M_ARM64)
constexpr std::string_view kHostArchTag = "arm64";
#elif defined(__x86_64__) || defined(_M_X64)
constexpr std::string_view kHostArchTag = "x86_64";
#else
constexpr std::string_view kHostArchTag = "other";
#endif

uint64_t CurrentPid() noexcept {
#ifdef _WIN32
  return static_cast<uint64_t>(::_getpid());
#else
  return static_cast<uint64_t>(::getpid());
#endif
}

std::filesystem::path MakeStagedLibPath(const std::filesystem::path& output_lib) {
  static std::atomic<uint64_t> seq{0u};
  return std::filesystem::path(fmt::format("{}.tmp.{}.{}", output_lib.string(), CurrentPid(),
                                           seq.fetch_add(1u, std::memory_order_relaxed)));
}

struct ScopedTempBuildDir {
  std::filesystem::path dir;
  ScopedTempBuildDir() {
    static std::atomic<uint64_t> seq{0u};
    std::error_code ec;
    const auto root = std::filesystem::temp_directory_path(ec);
    const auto stamp =
        static_cast<uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count());
    dir = (ec ? std::filesystem::path(".") : root) /
          fmt::format("svpp_native_obj_{}_{}_{}", CurrentPid(), stamp,
                      seq.fetch_add(1u, std::memory_order_relaxed));
    std::filesystem::create_directories(dir, ec);
  }
  ~ScopedTempBuildDir() {
    std::error_code ec;
    if (!dir.empty()) std::filesystem::remove_all(dir, ec);
  }
  ScopedTempBuildDir(const ScopedTempBuildDir&) = delete;
  ScopedTempBuildDir& operator=(const ScopedTempBuildDir&) = delete;
};

std::optional<std::filesystem::path> FindExecutableInPath(std::string_view name) {
  std::error_code ec;
  auto resolve = [&](const std::filesystem::path& p) -> std::optional<std::filesystem::path> {
    if (!std::filesystem::is_regular_file(p, ec) || ec) return std::nullopt;
#ifndef _WIN32
    if (::access(p.c_str(), X_OK) != 0) return std::nullopt;
#endif
    const auto canon = std::filesystem::weakly_canonical(p, ec);
    return ec ? p : canon;
  };
  if (std::filesystem::path direct(name); direct.has_parent_path()) return resolve(direct);
  const char* path_env = std::getenv("PATH");
  if (!path_env || !path_env[0]) return std::nullopt;
#ifdef _WIN32
  constexpr char kSep = ';';
#else
  constexpr char kSep = ':';
#endif
  for (std::string_view rem(path_env); !rem.empty();) {
    const size_t pos = rem.find(kSep);
    const std::string_view d = (pos == std::string_view::npos) ? rem : rem.substr(0u, pos);
    if (!d.empty()) {
      if (auto hit = resolve(std::filesystem::path(d) / std::string(name)); hit) return hit;
    }
    if (pos == std::string_view::npos) break;
    rem.remove_prefix(pos + 1u);
  }
  return std::nullopt;
}

// Executes a binary with an explicit argument vector (zero shell interpolation on POSIX).
std::string RunProcessArgsCapture(const std::vector<std::string>& args, int& exit_code) {
  exit_code = -1;
  if (args.empty()) return "empty command";
#ifdef _WIN32
  std::string cmd;
  for (size_t i = 0u; i < args.size(); ++i) {
    if (i > 0u) cmd.push_back(' ');
    cmd.push_back('"');
    for (const char c : args[i]) {
      if (c == '"') cmd.push_back('\\');
      cmd.push_back(c);
    }
    cmd.push_back('"');
  }
  FILE* pipe = _popen((cmd + " 2>&1").c_str(), "r");
  if (!pipe) return "failed to spawn compiler process";
  std::string out;
  std::array<char, 512> buf{};
  while (const size_t n = std::fread(buf.data(), 1u, buf.size(), pipe)) out.append(buf.data(), n);
  exit_code = (std::ferror(pipe) != 0) ? -1 : _pclose(pipe);
  return out;
#else
  int pipefd[2] = {-1, -1};
  if (::pipe(pipefd) != 0) return fmt::format("pipe() failed (errno={})", errno);
  (void)::fcntl(pipefd[0], F_SETFD, FD_CLOEXEC);
  (void)::fcntl(pipefd[1], F_SETFD, FD_CLOEXEC);
  posix_spawn_file_actions_t actions;
  if (::posix_spawn_file_actions_init(&actions) != 0) {
    ::close(pipefd[0]);
    ::close(pipefd[1]);
    return "posix_spawn_file_actions_init() failed";
  }
  (void)::posix_spawn_file_actions_adddup2(&actions, pipefd[1], STDOUT_FILENO);
  (void)::posix_spawn_file_actions_adddup2(&actions, pipefd[1], STDERR_FILENO);
  (void)::posix_spawn_file_actions_addclose(&actions, pipefd[0]);
  (void)::posix_spawn_file_actions_addclose(&actions, pipefd[1]);
  std::vector<char*> argv;
  argv.reserve(args.size() + 1u);
  for (const std::string& a : args) argv.push_back(const_cast<char*>(a.c_str()));
  argv.push_back(nullptr);
#ifdef __APPLE__
  char** envp = *_NSGetEnviron();
#else
  char** envp = environ;
#endif
  pid_t pid = -1;
  const int spawn_rc = ::posix_spawnp(&pid, argv[0], &actions, nullptr, argv.data(), envp);
  (void)::posix_spawn_file_actions_destroy(&actions);
  ::close(pipefd[1]);
  if (spawn_rc != 0) {
    ::close(pipefd[0]);
    return fmt::format("posix_spawnp('{}') failed (rc={})", args[0], spawn_rc);
  }
  std::string out;
  std::array<char, 1024> buf{};
  for (ssize_t n = 0; (n = ::read(pipefd[0], buf.data(), buf.size())) != 0;) {
    if (n > 0) out.append(buf.data(), static_cast<size_t>(n));
    else if (errno != EINTR) break;
  }
  ::close(pipefd[0]);
  int status = 0;
  while (::waitpid(pid, &status, 0) < 0) {
    if (errno != EINTR) return out;
  }
  exit_code = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
  return out;
#endif
}

struct ToolchainInfo {
  std::string compiler_exec;
  Blake3Digest fingerprint;
};

ToolchainInfo ResolveToolchainInfo() {
  auto get_env = [](const char* name) -> std::optional<std::string> {
    const char* v = std::getenv(name);
    if (!v || !v[0]) return std::nullopt;
    return std::string(v);
  };
  const auto env_cxx = get_env("CXX");
  const std::string raw_cxx = env_cxx ? *env_cxx : "c++";
  const auto resolved_opt = FindExecutableInPath(raw_cxx);
  const std::string resolved_str = resolved_opt ? resolved_opt->string() : raw_cxx;
  const auto sdkroot = get_env("SDKROOT");
  const auto macosx_deploy = get_env("MACOSX_DEPLOYMENT_TARGET");
  const auto developer_dir = get_env("DEVELOPER_DIR");
  const std::string cache_key = fmt::format(
      "{}\n{}\n{}:{}\n{}:{}\n{}:{}", raw_cxx, resolved_str, sdkroot ? 1 : 0,
      sdkroot ? *sdkroot : "", macosx_deploy ? 1 : 0, macosx_deploy ? *macosx_deploy : "",
      developer_dir ? 1 : 0, developer_dir ? *developer_dir : "");

  static std::mutex mu;
  static std::unordered_map<std::string, ToolchainInfo> cache;
  {
    std::lock_guard<std::mutex> lock(mu);
    if (const auto it = cache.find(cache_key); it != cache.end()) return it->second;
  }

  int ver_rc = 0;
  int mach_rc = 0;
  const std::string ver_out = RunProcessArgsCapture({resolved_str, "--version"}, ver_rc);
  const std::string mach_out = RunProcessArgsCapture({resolved_str, "-dumpmachine"}, mach_rc);
  Blake3Stream hs;
  hs.UpdateLenPrefixed("svpp.native_toolchain/1");
  hs.UpdateLenPrefixed(raw_cxx);
  hs.UpdateLenPrefixed(resolved_str);
  hs.UpdateU32(static_cast<uint32_t>(ver_rc));
  hs.UpdateLenPrefixed(ver_out);
  hs.UpdateU32(static_cast<uint32_t>(mach_rc));
  hs.UpdateLenPrefixed(mach_out);
  auto mix_opt_env = [&](std::string_view k, const std::optional<std::string>& v) {
    if (v) {
      hs.UpdateU8(1u);
      hs.UpdateLenPrefixed(k);
      hs.UpdateLenPrefixed(*v);
    } else {
      hs.UpdateU8(0u);
    }
  };
  mix_opt_env("SDKROOT", sdkroot);
  mix_opt_env("MACOSX_DEPLOYMENT_TARGET", macosx_deploy);
  mix_opt_env("DEVELOPER_DIR", developer_dir);
  hs.UpdateLenPrefixed(kHostOsTag);
  hs.UpdateLenPrefixed(kHostArchTag);
  hs.UpdateU32(static_cast<uint32_t>(kCompileFlags.size()));
  for (const std::string_view f : kCompileFlags) hs.UpdateLenPrefixed(f);
  hs.UpdateU32(static_cast<uint32_t>(kLinkFlags.size()));
  for (const std::string_view f : kLinkFlags) hs.UpdateLenPrefixed(f);
  hs.UpdateU32(kNativeCodegenAbiVersion);
  ToolchainInfo info{.compiler_exec = resolved_str, .fingerprint = hs.Finalize()};
  std::lock_guard<std::mutex> lock(mu);
  cache.emplace(cache_key, info);
  return info;
}

Result<std::vector<uint8_t>> ReadBinaryFile(const std::filesystem::path& path) {
  std::ifstream ifs(path, std::ios::binary | std::ios::ate);
  const std::streamoff sz = ifs.is_open() ? static_cast<std::streamoff>(ifs.tellg()) : std::streamoff{-1};
  if (sz < 0) return std::unexpected(Error::Make(ErrorCode::kIo, fmt::format("read '{}'", path.string())));
  std::vector<uint8_t> buf(static_cast<size_t>(sz));
  ifs.seekg(0, std::ios::beg);
  if (!buf.empty()) {
    ifs.read(reinterpret_cast<char*>(buf.data()), static_cast<std::streamsize>(buf.size()));
    if (!ifs.good()) return std::unexpected(Error::Make(ErrorCode::kIo, fmt::format("short read '{}'", path.string())));
  }
  return buf;
}

Status WriteBinaryFile(const std::filesystem::path& path, std::span<const uint8_t> bytes) {
  std::ofstream ofs(path, std::ios::binary | std::ios::trunc);
  if (ofs.is_open() && !bytes.empty()) {
    ofs.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
  }
  ofs.flush();
  if (!ofs.is_open() || !ofs.good()) {
    return std::unexpected(Error::Make(ErrorCode::kIo, fmt::format("write '{}'", path.string())));
  }
  return OkStatus();
}

[[maybe_unused]] uint16_t ReadLe16(std::span<const uint8_t> b, size_t off) noexcept {
  return static_cast<uint16_t>(static_cast<uint32_t>(b[off]) |
                               (static_cast<uint32_t>(b[off + 1u]) << 8u));
}

[[maybe_unused]] uint32_t ReadLe32(std::span<const uint8_t> b, size_t off) noexcept {
  return static_cast<uint32_t>(b[off]) | (static_cast<uint32_t>(b[off + 1u]) << 8u) |
         (static_cast<uint32_t>(b[off + 2u]) << 16u) |
         (static_cast<uint32_t>(b[off + 3u]) << 24u);
}

bool IsPlausibleNativeBinary(std::span<const uint8_t> b, bool is_shared_lib) noexcept {
#ifdef __APPLE__
  if (b.size() < 32u) return false;
  if (ReadLe32(b, 0u) != 0xFEEDFACFu) return false;  // MH_MAGIC_64
  const uint32_t cputype = ReadLe32(b, 4u);
#if defined(__aarch64__) || defined(__arm64__)
  if (cputype != 0x0100000Cu) return false;  // CPU_TYPE_ARM64
#elif defined(__x86_64__)
  if (cputype != 0x01000007u) return false;  // CPU_TYPE_X86_64
#else
  (void)cputype;
#endif
  const uint32_t filetype = ReadLe32(b, 12u);
  if (filetype != (is_shared_lib ? 6u /*MH_DYLIB*/ : 1u /*MH_OBJECT*/)) return false;
  const uint32_t ncmds = ReadLe32(b, 16u);
  const uint32_t sizeofcmds = ReadLe32(b, 20u);
  return ncmds > 0u && (32u + static_cast<uint64_t>(sizeofcmds) <= b.size());
#elif defined(__linux__)
  if (b.size() < 64u) return false;
  if (b[0] != 0x7Fu || b[1] != 'E' || b[2] != 'L' || b[3] != 'F') return false;
  if (b[4] != 2u /*ELFCLASS64*/ || b[5] != 1u /*ELFDATA2LSB*/) return false;
  const uint16_t e_type = ReadLe16(b, 16u);
  if (e_type != (is_shared_lib ? 3u /*ET_DYN*/ : 1u /*ET_REL*/)) return false;
  const uint16_t e_machine = ReadLe16(b, 18u);
#if defined(__aarch64__)
  return e_machine == 183u;  // EM_AARCH64
#elif defined(__x86_64__)
  return e_machine == 62u;   // EM_X86_64
#else
  (void)e_machine;
  return true;
#endif
#elif defined(_WIN32)
  auto match_machine = [](uint16_t m) noexcept -> bool {
#if defined(_M_X64)
    return m == 0x8664u;
#elif defined(_M_ARM64)
    return m == 0xAA64u;
#else
    return m != 0u;
#endif
  };
  if (is_shared_lib) {
    if (b.size() < 64u || b[0] != 'M' || b[1] != 'Z') return false;
    const uint32_t pe_off = ReadLe32(b, 60u);
    if (static_cast<uint64_t>(pe_off) + 24u > b.size()) return false;
    if (b[pe_off] != 'P' || b[pe_off + 1u] != 'E' || b[pe_off + 2u] != 0u ||
        b[pe_off + 3u] != 0u) {
      return false;
    }
    const uint16_t machine = ReadLe16(b, static_cast<size_t>(pe_off) + 4u);
    const uint16_t chars = ReadLe16(b, static_cast<size_t>(pe_off) + 22u);
    return match_machine(machine) && ((chars & 0x2000u) != 0u /*IMAGE_FILE_DLL*/);
  }
  if (b.size() < 20u) return false;
  return match_machine(ReadLe16(b, 0u)) && ReadLe16(b, 2u) > 0u;
#else
  (void)is_shared_lib;
  return b.size() >= 64u && b[0] == 0x7Fu && b[1] == 'E' && b[2] == 'L' && b[3] == 'F';
#endif
}

std::string SanitizeUnitToken(std::string_view unit_id) {
  std::string out;
  out.reserve(unit_id.size());
  for (const char c : unit_id) {
    const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
                    c == '_' || c == '-';
    out.push_back(ok ? c : '_');
  }
  return out.empty() ? std::string("unit") : out;
}

Status ChmodAndAtomicRename(const std::filesystem::path& staged,
                            const std::filesystem::path& target) {
  std::error_code ec;
#ifndef _WIN32
  if (::chmod(staged.c_str(), static_cast<mode_t>(0755)) != 0) {
    (void)std::filesystem::remove(staged, ec);
    return std::unexpected(Error::Make(ErrorCode::kIo, fmt::format("chmod 0755 '{}'", staged.string())));
  }
#endif
  std::filesystem::rename(staged, target, ec);
  if (ec) {
    std::error_code rm_ec;
    (void)std::filesystem::remove(staged, rm_ec);
    return std::unexpected(Error::Make(
        ErrorCode::kIo, fmt::format("rename '{}' -> '{}': {}", staged.string(), target.string(), ec.message())));
  }
  return OkStatus();
}

struct PreparedUnit {
  NativePartitionUnit desc;
  Blake3Digest obj_key;
  std::filesystem::path obj_path;
  bool from_cache = false;
};

Blake3Digest ComputeObjCacheKey(const Blake3Digest& rt_hash, const Blake3Digest& pub_h_hash,
                                bool is_driver, const Blake3Digest& unit_hash,
                                const Blake3Digest& toolchain_fp) noexcept {
  Blake3Stream hs;
  hs.UpdateLenPrefixed("svpp.native_obj/1");
  hs.Update(rt_hash.bytes);
  hs.UpdateU8(is_driver ? 1u : 0u);
  const Blake3Digest zero{};
  hs.Update(is_driver ? pub_h_hash.bytes : zero.bytes);
  hs.Update(unit_hash.bytes);
  hs.Update(toolchain_fp.bytes);
  hs.UpdateU32(static_cast<uint32_t>(kCompileFlags.size()));
  for (const std::string_view f : kCompileFlags) hs.UpdateLenPrefixed(f);
  hs.UpdateU32(kNativeCodegenAbiVersion);
  return hs.Finalize();
}

Blake3Digest ComputeSoCacheKey(const std::vector<PreparedUnit>& units,
                               const Blake3Digest& toolchain_fp) noexcept {
  Blake3Stream hs;
  hs.UpdateLenPrefixed("svpp.native_so/1");
  hs.UpdateU32(static_cast<uint32_t>(units.size()));
  for (const PreparedUnit& u : units) {
    hs.UpdateLenPrefixed(u.desc.unit_id);
    hs.Update(u.obj_key.bytes);
  }
  hs.Update(toolchain_fp.bytes);
  hs.UpdateU32(static_cast<uint32_t>(kLinkFlags.size()));
  for (const std::string_view f : kLinkFlags) hs.UpdateLenPrefixed(f);
  hs.UpdateU32(kNativeCodegenAbiVersion);
  return hs.Finalize();
}

Status RunToolchainAndVerify(const std::vector<std::string>& args,
                             const std::filesystem::path& expected_out, std::string_view label) {
  int rc = 0;
  const std::string log = RunProcessArgsCapture(args, rc);
  std::error_code ec;
  if (rc != 0 || !std::filesystem::is_regular_file(expected_out, ec) || ec) {
    std::error_code rm_ec;
    (void)std::filesystem::remove(expected_out, rm_ec);
    return std::unexpected(
        Error::Make(ErrorCode::kCompile, fmt::format("{} failed (rc={}): {}", label, rc, log)));
  }
  return OkStatus();
}

Status CompileUnitsBatch(const std::string& cxx, const std::filesystem::path& include_dir,
                         std::vector<PreparedUnit>& units, const std::vector<size_t>& indices,
                         uint32_t compile_jobs, const std::optional<CasStore>& cas) {
  if (indices.empty()) return OkStatus();
  std::vector<Status> results(indices.size(), OkStatus());
  const uint32_t jobs = std::max<uint32_t>(
      1u, std::min<uint32_t>(compile_jobs, static_cast<uint32_t>(indices.size())));
  auto run_slot = [&](size_t slot) {
    const PreparedUnit& u = units[indices[slot]];
    std::vector<std::string> args{cxx};
    for (const std::string_view f : kCompileFlags) args.emplace_back(f);
    if (!include_dir.empty()) args.emplace_back("-I" + include_dir.string());
    args.insert(args.end(), {"-c", u.desc.source_path.string(), "-o", u.obj_path.string()});
    Status st = RunToolchainAndVerify(args, u.obj_path, fmt::format("unit '{}' compile", u.desc.unit_id));
    if (st && cas) {
      if (auto bytes = ReadBinaryFile(u.obj_path); bytes) {
        (void)cas->PutEnvelopedCompressedBlob(kNativeObjNs, u.obj_key, *bytes);
      }
    }
    results[slot] = std::move(st);
  };
  if (jobs <= 1u) {
    for (size_t s = 0u; s < indices.size(); ++s) run_slot(s);
  } else {
    std::atomic<size_t> next{0u};
    std::vector<std::thread> workers;
    workers.reserve(jobs);
    for (uint32_t w = 0u; w < jobs; ++w) {
      workers.emplace_back([&]() {
        for (size_t s = next.fetch_add(1u, std::memory_order_relaxed); s < indices.size();
             s = next.fetch_add(1u, std::memory_order_relaxed)) run_slot(s);
      });
    }
    for (std::thread& t : workers) t.join();
  }
  for (Status& st : results) if (!st) return std::unexpected(std::move(st.error()));
  return OkStatus();
}

Result<std::filesystem::path> CompileUnitsCachedImpl(
    const std::filesystem::path& include_dir, const std::filesystem::path& header_path,
    const std::optional<std::filesystem::path>& rt_header_path,
    const std::vector<NativePartitionUnit>& raw_units, const std::filesystem::path& output_lib,
    const NativeCacheOptions& cache_opts, NativeCompileCacheStats* stats) {
  NativeCompileCacheStats local_stats{};
  struct StatsGuard {
    NativeCompileCacheStats* dst = nullptr;
    const NativeCompileCacheStats& src;
    ~StatsGuard() {
      if (dst != nullptr) *dst = src;
    }
  } stats_guard{stats, local_stats};
  if (raw_units.empty()) {
    return std::unexpected(Error::Make(ErrorCode::kInvalidOption, "no translation units"));
  }
  if (const auto parent = output_lib.parent_path(); !parent.empty()) {
    std::error_code ec;
    std::filesystem::create_directories(parent, ec);
    if (ec) {
      return std::unexpected(
          Error::Make(ErrorCode::kIo, fmt::format("mkdir '{}': {}", parent.string(), ec.message())));
    }
  }
  std::optional<CasStore> cas;
  if (!cache_opts.disable_cache) {
    if (const auto r = svpp::cache::ResolveDefaultCacheDir(cache_opts.cache_dir); !r.disabled && !r.dir.empty()) {
      cas.emplace(r.dir);
    }
  }
  const ToolchainInfo tc = ResolveToolchainInfo();
  Blake3Digest rt_hash{};
  if (rt_header_path) { SVPP_ASSIGN_OR_RETURN(rt_hash, Blake3Stream::HashFile(*rt_header_path)); }
  SVPP_ASSIGN_OR_RETURN(const Blake3Digest pub_h_hash, Blake3Stream::HashFile(header_path));
  std::vector<PreparedUnit> units;
  units.reserve(raw_units.size());
  for (const NativePartitionUnit& u : raw_units) {
    SVPP_ASSIGN_OR_RETURN(const Blake3Digest unit_hash, Blake3Stream::HashFile(u.source_path));
    units.push_back(PreparedUnit{u, ComputeObjCacheKey(rt_hash, pub_h_hash, u.is_driver, unit_hash, tc.fingerprint), {}, false});
  }
  const Blake3Digest so_key = ComputeSoCacheKey(units, tc.fingerprint);
  if (cas) {
    if (const auto hit = cas->GetEnvelopedCompressedBlob(kNativeSoNs, so_key);
        hit && *hit && IsPlausibleNativeBinary(**hit, /*is_shared_lib=*/true)) {
      const auto staged = MakeStagedLibPath(output_lib);
      if (Status ws = WriteBinaryFile(staged, **hit); !ws) {
        std::error_code rm_ec;
        (void)std::filesystem::remove(staged, rm_ec);
        return std::unexpected(std::move(ws.error()));
      }
      SVPP_RETURN_IF_ERROR(ChmodAndAtomicRename(staged, output_lib));
      local_stats.linked_so_hit = true;
      return output_lib;
    }
  }
  ScopedTempBuildDir build_dir;
  std::vector<size_t> miss_indices;
  for (size_t i = 0u; i < units.size(); ++i) {
    units[i].obj_path = build_dir.dir / fmt::format("{:04d}_{}.o", i, SanitizeUnitToken(units[i].desc.unit_id));
    bool restored = false;
    if (cas) {
      if (const auto obj = cas->GetEnvelopedCompressedBlob(kNativeObjNs, units[i].obj_key);
          obj && *obj && IsPlausibleNativeBinary(**obj, /*is_shared_lib=*/false) &&
          WriteBinaryFile(units[i].obj_path, **obj).has_value()) {
        units[i].from_cache = true;
        restored = true;
        ++local_stats.obj_hits;
      }
    }
    if (!restored) { ++local_stats.obj_misses; miss_indices.push_back(i); }
  }
  auto link_staged = [&](const std::filesystem::path& staged) {
    std::vector<std::string> args{tc.compiler_exec};
    for (const std::string_view f : kLinkFlags) args.emplace_back(f);
    for (const PreparedUnit& u : units) args.push_back(u.obj_path.string());
    args.insert(args.end(), {"-o", staged.string()});
    return RunToolchainAndVerify(args, staged, "native link");
  };
  SVPP_RETURN_IF_ERROR(CompileUnitsBatch(tc.compiler_exec, include_dir, units, miss_indices,
                                         cache_opts.compile_jobs, cas));
  const auto staged_lib = MakeStagedLibPath(output_lib);
  Status link_st = link_staged(staged_lib);
  if (!link_st && local_stats.obj_hits > 0u) {
    std::vector<size_t> cached_indices;
    for (size_t i = 0u; i < units.size(); ++i) {
      if (units[i].from_cache) { units[i].from_cache = false; cached_indices.push_back(i); }
    }
    local_stats.obj_hits = 0u;
    local_stats.obj_misses += static_cast<uint32_t>(cached_indices.size());
    SVPP_RETURN_IF_ERROR(CompileUnitsBatch(tc.compiler_exec, include_dir, units, cached_indices,
                                           cache_opts.compile_jobs, cas));
    link_st = link_staged(staged_lib);
  }
  if (!link_st) return std::unexpected(std::move(link_st.error()));
  if (cas) {
    if (auto bytes = ReadBinaryFile(staged_lib); bytes) {
      (void)cas->PutEnvelopedCompressedBlob(kNativeSoNs, so_key, *bytes);
    }
  }
  SVPP_RETURN_IF_ERROR(ChmodAndAtomicRename(staged_lib, output_lib));
  return output_lib;
}

}  // namespace

Result<std::filesystem::path> CompileNativeEmbedLibraryCached(
    const NativeExportArtifacts& artifacts, const std::filesystem::path& output_lib,
    const NativeCacheOptions& cache_opts, NativeCompileCacheStats* stats) {
  std::vector<NativePartitionUnit> units{{
      .unit_id = "fused",
      .source_path = artifacts.source_path,
      .is_driver = true,
  }};
  return CompileUnitsCachedImpl(artifacts.header_path.parent_path(), artifacts.header_path,
                                std::nullopt, units, output_lib, cache_opts, stats);
}

Result<std::filesystem::path> CompileNativeSplitLibraryCached(
    const NativeSplitExportArtifacts& artifacts, const std::filesystem::path& output_lib,
    const NativeCacheOptions& cache_opts, NativeCompileCacheStats* stats) {
  return CompileUnitsCachedImpl(artifacts.header_path.parent_path(), artifacts.header_path,
                                artifacts.runtime_header_path, artifacts.units, output_lib,
                                cache_opts, stats);
}

}  // namespace svpp::sim
