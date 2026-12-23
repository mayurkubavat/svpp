/// @file cli_compat_helpers.cpp
/// @brief Path/executable resolution, pre-scanning, unified seed parsing, language edition,
///        SDF/liblist/define/param helpers, and filelist result wiring (`apps/svpp`).

#ifdef _WIN32
#ifndef _CRT_RAND_S
#define _CRT_RAND_S
#endif
#endif

#include <fmt/format.h>

#ifdef __APPLE__
#include <mach-o/dyld.h>
#elif defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <fcntl.h>
#if defined(__linux__)
#include <sys/random.h>
#endif
#include <unistd.h>
#endif

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <fstream>
#include <string>
#include <string_view>
#include <vector>

#include "cli_compat.hpp"
#include "cli_cov_uvm.hpp"
#include "svpp/base/text_util.hpp"

namespace svpp::cli {

namespace {

std::string_view TrimAscii(std::string_view s) noexcept {
  while (!s.empty() && (s.front() == ' ' || s.front() == '\t' || s.front() == '\r')) {
    s.remove_prefix(1u);
  }
  while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r')) {
    s.remove_suffix(1u);
  }
  return s;
}

}  // namespace

bool MatchCliFlagValue(int argc, char** argv, int& i, std::initializer_list<std::string_view> flags,
                       std::string_view& val_out, svpp::Status& err_out) {
  const std::string_view arg(argv[i]);
  for (const std::string_view key : flags) {
    if (arg == key) {
      if (i + 1 >= argc) {
        err_out = std::unexpected(svpp::Error::Make(
            svpp::ErrorCode::kInvalidOption, fmt::format("missing argument for option '{}'", key)));
        return true;
      }
      val_out = argv[++i];
      return true;
    }
    if (arg.size() > key.size() && arg.starts_with(key) && arg[key.size()] == '=') {
      val_out = arg.substr(key.size() + 1u);
      if (val_out.empty()) {
        err_out = std::unexpected(svpp::Error::Make(
            svpp::ErrorCode::kInvalidOption, fmt::format("missing argument for option '{}'", key)));
      }
      return true;
    }
  }
  return false;
}

bool ValidateCoverageMetrics(std::string_view flag, std::string_view raw, svpp::Status& err_out) {
  if (raw.empty()) {
    err_out = std::unexpected(svpp::Error::Make(
        svpp::ErrorCode::kInvalidOption, fmt::format("missing coverage metric for '{}'", flag)));
    return false;
  }
  size_t pos = 0;
  bool any = false;
  while (pos <= raw.size()) {
    const size_t sep = raw.find_first_of("+:", pos);
    const std::string_view tok =
        (sep == std::string_view::npos) ? raw.substr(pos) : raw.substr(pos, sep - pos);
    if (!tok.empty()) {
      any = true;
      const std::string low = svpp::base::ToLowerAscii(tok);
      const bool valid =
          (low == "line" || low == "branch" || low == "cond" || low == "fsm" || low == "tgl" ||
           low == "toggle" || low == "assert" || low == "all" || low == "stmt" ||
           low == "statement" || low == "block" || low == "expr" || low == "functional" ||
           low == "code" || low == "a" || low == "b" || low == "e" || low == "f" || low == "u");
      if (!valid) {
        err_out = std::unexpected(
            svpp::Error::Make(svpp::ErrorCode::kInvalidOption,
                              fmt::format("invalid coverage metric '{}' for '{}'", tok, flag)));
        return false;
      }
    }
    if (sep == std::string_view::npos) {
      break;
    }
    pos = sep + 1u;
  }
  if (!any) {
    err_out = std::unexpected(svpp::Error::Make(
        svpp::ErrorCode::kInvalidOption, fmt::format("missing coverage metric for '{}'", flag)));
    return false;
  }
  return true;
}

svpp::Status ApplyNtbOptsValue(std::string_view val, ParsedInputs& in) {
  const std::string low = svpp::base::ToLowerAscii(val);
  if (low == "uvm" || low == "uvm-1.1" || low == "uvm-1.2") {
    in.enable_uvm = true;
    in.enable_uvm_2020 = false;
    return svpp::OkStatus();
  }
  if (low == "uvm-2020" || low == "uvm-ieee") {
    in.enable_uvm = true;
    in.enable_uvm_2020 = true;
    return svpp::OkStatus();
  }
  return std::unexpected(svpp::Error::Make(
      svpp::ErrorCode::kInvalidOption,
      fmt::format("invalid -ntb_opts '{}' (expected uvm|uvm-1.1|uvm-1.2|uvm-2020|uvm-ieee)", val)));
}

svpp::Status ApplyRuntimeFinishPlusarg(std::string_view stripped_pa,
                                       std::optional<uint64_t>& max_time) {
  std::string_view ticks_raw;
  if (constexpr std::string_view kFin = "vcs+finish+"; stripped_pa.starts_with(kFin)) {
    ticks_raw = stripped_pa.substr(kFin.size());
  } else if (constexpr std::string_view kStop = "vcs+stop+"; stripped_pa.starts_with(kStop)) {
    ticks_raw = stripped_pa.substr(kStop.size());
  } else {
    return svpp::OkStatus();
  }
  auto parsed = ParseCliU64("+finish", ticks_raw);
  if (!parsed.has_value()) {
    return std::unexpected(svpp::Error::Make(
        svpp::ErrorCode::kInvalidOption,
        fmt::format("invalid finish time '{}' in runtime finish option", ticks_raw)));
  }
  if (!max_time.has_value()) {
    max_time = *parsed;
  }
  return svpp::OkStatus();
}

std::filesystem::path ResolveCliPath(const std::optional<std::filesystem::path>& cli_cwd,
                                     std::string_view raw) {
  std::filesystem::path p(raw);
  if (cli_cwd.has_value() && p.is_relative()) {
    return *cli_cwd / p;
  }
  return p;
}

std::filesystem::path ResolveCliLibPath(const std::optional<std::filesystem::path>& cli_cwd,
                                        std::string_view raw) {
  const bool has_sep =
      (raw.find('/') != std::string_view::npos) || (raw.find('\\') != std::string_view::npos);
  if (has_sep) {
    return ResolveCliPath(cli_cwd, raw);
  }
  return {raw};
}

std::filesystem::path ResolveSelfExecutablePath(const char* argv0) {
  std::error_code ec;
  std::filesystem::path bin;
#ifdef __APPLE__
  uint32_t size = 1024u;
  std::string buf(size, '\0');
  if (::_NSGetExecutablePath(buf.data(), &size) != 0 && size > 0u) {
    buf.resize(size);
    if (::_NSGetExecutablePath(buf.data(), &size) != 0) {
      buf.clear();
    }
  }
  if (!buf.empty()) {
    const size_t nul = buf.find('\0');
    if (nul != std::string::npos) {
      buf.resize(nul);
    }
    if (!buf.empty()) {
      bin = std::filesystem::weakly_canonical(std::filesystem::path(buf), ec);
      if (ec) {
        bin = std::filesystem::path(buf);
      }
    }
  }
#elif defined(__linux__)
  if (std::filesystem::exists("/proc/self/exe", ec) && !ec) {
    bin = std::filesystem::weakly_canonical("/proc/self/exe", ec);
  }
#elif defined(_WIN32)
  std::wstring wbuf(1024u, L'\0');
  DWORD len = ::GetModuleFileNameW(nullptr, wbuf.data(), static_cast<DWORD>(wbuf.size()));
  if (len >= wbuf.size()) {
    wbuf.resize(32768u, L'\0');
    len = ::GetModuleFileNameW(nullptr, wbuf.data(), static_cast<DWORD>(wbuf.size()));
  }
  if (len > 0u && len < wbuf.size()) {
    wbuf.resize(len);
    bin = std::filesystem::weakly_canonical(std::filesystem::path(wbuf), ec);
    if (ec) {
      bin = std::filesystem::path(wbuf);
    }
  }
#endif
  if (bin.empty() && argv0 != nullptr && argv0[0] != '\0') {
    ec.clear();
    bin = std::filesystem::weakly_canonical(argv0, ec);
    if (ec) {
      bin = std::filesystem::path(argv0);
    }
  }
  return bin;
}

void PreScanOutputFlags(int argc, char** argv, int start_idx, bool& json_mode, bool& stats_json,
                        DiagCliOptions& diag_opts) {
  for (int i = start_idx; i < argc; ++i) {
    const std::string_view arg(argv[i]);
    if (arg == "--") {
      break;
    }
    if (arg == "--json") {
      json_mode = true;
    } else if (arg == "--stats-json") {
      stats_json = true;
    } else if (arg == "--diag-format" && i + 1 < argc) {
      if (auto parsed = svpp::ParseDiagnosticFormat(argv[++i]); parsed.has_value()) {
        diag_opts.format = *parsed;
        diag_opts.explicit_format = true;
      }
    } else if (arg.starts_with("--diag-format=")) {
      if (auto parsed = svpp::ParseDiagnosticFormat(arg.substr(14u)); parsed.has_value()) {
        diag_opts.format = *parsed;
        diag_opts.explicit_format = true;
      }
    }
  }
}

bool PreScanHasFlag(int argc, char** argv, int start_idx, std::string_view flag) {
  for (int i = start_idx; i < argc; ++i) {
    const std::string_view arg(argv[i]);
    if (arg == "--") {
      break;
    }
    if (arg == flag) {
      return true;
    }
  }
  return false;
}

uint32_t DrawRandomSeed32() {
  uint32_t s = 0u;
#ifdef __APPLE__
  s = ::arc4random();
#elif defined(_WIN32)
  unsigned int raw = 0u;
  if (::rand_s(&raw) == 0) {
    s = static_cast<uint32_t>(raw);
  }
#else
  bool got_entropy = false;
#if defined(__linux__)
  if (::getrandom(&s, sizeof(s), GRND_NONBLOCK) == static_cast<ssize_t>(sizeof(s))) {
    got_entropy = true;
  }
#endif
  if (!got_entropy) {
    const int fd = ::open("/dev/urandom", O_RDONLY);
    if (fd >= 0) {
      if (::read(fd, &s, sizeof(s)) != static_cast<ssize_t>(sizeof(s))) {
        s = 0u;
      }
      ::close(fd);
    }
  }
#endif
  if (s == 0u) {
    static std::atomic<uint32_t> fallback_seq{0x9E3779B9u};
    const uint32_t seq = fallback_seq.fetch_add(0x9E3779B9u, std::memory_order_relaxed);
    const auto now =
        static_cast<uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count());
    uint32_t mixed = static_cast<uint32_t>(now ^ (now >> 32u)) ^ seq;
    mixed ^= mixed >> 16u;
    mixed *= 0x7FEB352Du;
    mixed ^= mixed >> 15u;
    s = mixed;
  }
  return s == 0u ? 1u : s;
}

svpp::Result<uint32_t> ParseSeedToken(std::string_view flag, std::string_view raw) {
  const std::string low = svpp::base::ToLowerAscii(raw);
  if (low == "random" || low == "automatic") {
    return DrawRandomSeed32();
  }
  return ParseCliU32(flag, raw);
}

bool TryConsumeSeedOption(int argc, char** argv, int& i, std::optional<uint32_t>& seed_out,
                          std::vector<std::string>& plusargs_out, svpp::Status& err_out) {
  const std::string_view arg(argv[i]);
  std::string_view val;
  if (MatchCliFlagValue(argc, argv, i, {"--seed", "-seed"}, val, err_out)) {
    if (err_out.has_value()) {
      auto parsed = ParseCliU32(arg, val);
      if (!parsed.has_value()) {
        err_out = std::unexpected(std::move(parsed).error());
      } else {
        seed_out = *parsed;
      }
    }
    return true;
  }
  if (MatchCliFlagValue(argc, argv, i, {"-svseed", "-sv_seed"}, val, err_out)) {
    if (err_out.has_value()) {
      auto parsed = ParseSeedToken(arg, val);
      if (!parsed.has_value()) {
        err_out = std::unexpected(std::move(parsed).error());
      } else {
        seed_out = *parsed;
      }
    }
    return true;
  }
  constexpr std::string_view kNtbSeedPrefix = "+ntb_random_seed=";
  if (arg.starts_with(kNtbSeedPrefix)) {
    const std::string_view raw = arg.substr(kNtbSeedPrefix.size());
    auto parsed = ParseSeedToken("+ntb_random_seed", raw);
    if (!parsed.has_value()) {
      err_out = std::unexpected(std::move(parsed).error());
      return true;
    }
    seed_out = *parsed;
    plusargs_out.push_back(fmt::format("ntb_random_seed={}", *parsed));
    return true;
  }
  if (arg == "+ntb_random_seed_automatic") {
    const uint32_t drawn = DrawRandomSeed32();
    seed_out = drawn;
    plusargs_out.emplace_back("ntb_random_seed_automatic");
    plusargs_out.push_back(fmt::format("ntb_random_seed={}", drawn));
    return true;
  }
  return false;
}

std::optional<sv::syntax::LrmEdition> ParseLrmEditionCompat(std::string_view token) {
  if (!token.empty() && (token.front() == '-' || token.front() == '+')) {
    token.remove_prefix(1u);
  }
  if (token == "sverilog" || token == "sv" || token == "sv23") {
    return sv::syntax::LrmEdition::kSv2023;
  }
  if (token == "sv17") {
    return sv::syntax::LrmEdition::kSv2017;
  }
  if (token == "sv12") {
    return sv::syntax::LrmEdition::kSv2012;
  }
  if (token == "sv09") {
    return sv::syntax::LrmEdition::kSv2009;
  }
  if (token == "v2k" || token == "v2001") {
    return sv::syntax::LrmEdition::kVerilog2001;
  }
  if (token == "v95") {
    return sv::syntax::LrmEdition::kVerilog1995;
  }
  return sv::syntax::ParseLrmEdition(token);
}

svpp::Result<CliSdfSpec> ParseSdfCliSpec(std::string_view spec,
                                         std::optional<svpp::ir::MtmCorner> forced_corner,
                                         const std::optional<std::filesystem::path>& base_dir) {
  std::string_view rest = TrimAscii(spec);
  if (rest.empty()) {
    return std::unexpected(
        svpp::Error::Make(svpp::ErrorCode::kInvalidOption, "empty SDF specification"));
  }
  std::optional<svpp::ir::MtmCorner> corner = forced_corner;
  if (rest.starts_with("min:") || rest.starts_with("MIN:")) {
    if (!corner.has_value()) {
      corner = svpp::ir::MtmCorner::kMin;
    }
    rest.remove_prefix(4u);
  } else if (rest.starts_with("typ:") || rest.starts_with("TYP:")) {
    if (!corner.has_value()) {
      corner = svpp::ir::MtmCorner::kTyp;
    }
    rest.remove_prefix(4u);
  } else if (rest.starts_with("max:") || rest.starts_with("MAX:")) {
    if (!corner.has_value()) {
      corner = svpp::ir::MtmCorner::kMax;
    }
    rest.remove_prefix(4u);
  }

  std::string scope;
  std::string_view file_part = rest;
  const size_t eq = rest.find('=');
  if (eq != std::string_view::npos) {
    scope = std::string(TrimAscii(rest.substr(0, eq)));
    file_part = TrimAscii(rest.substr(eq + 1u));
  } else {
    const size_t colon = rest.find(':');
    const bool is_win_drive =
        (colon == 1u && rest.size() > 2u && (rest[2] == '\\' || rest[2] == '/'));
    if (colon != std::string_view::npos && !is_win_drive) {
      scope = std::string(TrimAscii(rest.substr(0, colon)));
      file_part = TrimAscii(rest.substr(colon + 1u));
    }
  }
  if (file_part.empty()) {
    return std::unexpected(
        svpp::Error::Make(svpp::ErrorCode::kInvalidOption,
                          fmt::format("missing SDF file path in specification '{}'", spec)));
  }
  while (!scope.empty() && scope.front() == '/') {
    scope.erase(scope.begin());
  }
  for (char& ch : scope) {
    if (ch == '/') {
      ch = '.';
    }
  }
  return CliSdfSpec{
      .path = ResolveCliPath(base_dir, file_part),
      .scope_path = std::move(scope),
      .corner = corner,
  };
}

svpp::Status LoadSvLiblistFile(const std::filesystem::path& path,
                               std::vector<std::filesystem::path>& sv_roots,
                               std::vector<std::filesystem::path>& sv_libs_out) {
  std::ifstream ifs(path);
  if (!ifs.is_open()) {
    return std::unexpected(svpp::Error::Make(
        svpp::ErrorCode::kIo, fmt::format("cannot open -sv_liblist file '{}'", path.string())));
  }
  const std::filesystem::path parent_dir = path.parent_path();
  bool added_parent_root = false;
  size_t line_no = 0;
  std::string line;
  while (std::getline(ifs, line)) {
    ++line_no;
    std::string_view s = TrimAscii(line);
    if (s.empty() || s.starts_with('#') || s == "//" || s.starts_with("// ") ||
        s.starts_with("//\t")) {
      continue;
    }
    if (s.front() == '"' || s.front() == '\'') {
      const char q = s.front();
      const size_t endq = s.find(q, 1u);
      if (endq == std::string_view::npos) {
        return std::unexpected(
            svpp::Error::Make(svpp::ErrorCode::kInvalidOption,
                              fmt::format("unclosed quote in -sv_liblist file '{}' at line {}",
                                          path.string(), line_no)));
      }
      s = s.substr(1u, endq - 1u);
    } else {
      for (size_t pos = 1u; pos < s.size(); ++pos) {
        const char prev = s[pos - 1u];
        if (prev != ' ' && prev != '\t') {
          continue;
        }
        if (s[pos] == '#' || (s[pos] == '/' && pos + 1u < s.size() && s[pos + 1u] == '/')) {
          s = TrimAscii(s.substr(0, pos));
          break;
        }
      }
    }
    if (s.empty()) {
      continue;
    }
    const std::filesystem::path entry(s);
    const bool has_sep =
        (s.find('/') != std::string_view::npos) || (s.find('\\') != std::string_view::npos);
    if (entry.is_absolute()) {
      sv_libs_out.push_back(entry);
    } else if (has_sep && !parent_dir.empty()) {
      sv_libs_out.push_back(parent_dir / entry);
    } else {
      if (!added_parent_root && !parent_dir.empty()) {
        sv_roots.push_back(parent_dir);
        added_parent_root = true;
      }
      sv_libs_out.push_back(entry);
    }
  }
  return svpp::OkStatus();
}

svpp::Status CheckPositionalNotCSource(std::string_view raw) {
  const std::filesystem::path p(raw);
  const std::string ext = svpp::base::ToLowerAscii(p.extension().string());
  if (ext == ".c" || ext == ".cc" || ext == ".cpp" || ext == ".cxx") {
    return std::unexpected(svpp::Error::Make(
        svpp::ErrorCode::kInvalidOption,
        fmt::format("C/C++ source file '{}' cannot be compiled directly as SystemVerilog; "
                    "compile it into a shared library and pass it via '-sv_lib <path>'",
                    raw)));
  }
  return svpp::OkStatus();
}

bool TryConsumeExistingCSourceArg(std::string_view raw,
                                  const std::optional<std::filesystem::path>& cli_cwd,
                                  std::vector<std::filesystem::path>& c_sources_out,
                                  svpp::Status& err_out) {
  const std::filesystem::path p(raw);
  const std::string ext = svpp::base::ToLowerAscii(p.extension().string());
  if (ext != ".c" && ext != ".cc" && ext != ".cpp" && ext != ".cxx" && ext != ".o" && ext != ".a") {
    return false;
  }
  const std::filesystem::path resolved = ResolveCliPath(cli_cwd, raw);
  std::error_code ec;
  if (std::filesystem::is_regular_file(resolved, ec) && !ec) {
    c_sources_out.push_back(resolved);
    return true;
  }
  err_out = CheckPositionalNotCSource(raw);
  return true;
}

svpp::Status ParseValidatedDefine(std::string_view kv,
                                  std::unordered_map<std::string, std::string>& out) {
  if (kv.empty()) {
    return std::unexpected(
        svpp::Error::Make(svpp::ErrorCode::kInvalidOption, "empty macro name in '-D'/'define'"));
  }
  const size_t eq = kv.find('=');
  if (eq == 0u) {
    return std::unexpected(svpp::Error::Make(
        svpp::ErrorCode::kInvalidOption, fmt::format("missing macro name before '=' in '{}'", kv)));
  }
  if (eq == std::string_view::npos) {
    out.insert_or_assign(std::string(kv), std::string{});
  } else {
    out.insert_or_assign(std::string(kv.substr(0, eq)), std::string(kv.substr(eq + 1u)));
  }
  return svpp::OkStatus();
}

svpp::Status ParseValidatedParamOverride(std::string_view kv,
                                         std::unordered_map<std::string, std::string>& out) {
  const size_t eq = kv.find('=');
  if (eq == std::string_view::npos || eq == 0u || eq + 1u >= kv.size()) {
    return std::unexpected(
        svpp::Error::Make(svpp::ErrorCode::kInvalidOption,
                          fmt::format("parameter override '{}' requires 'NAME=VALUE' syntax", kv)));
  }
  out.insert_or_assign(std::string(kv.substr(0, eq)), std::string(kv.substr(eq + 1u)));
  return svpp::OkStatus();
}

void SyncParsedInputsToCovUvm(const ParsedInputs& in, CovUvmCliOptions& cov_uvm_opts) {
  if (in.enable_uvm) {
    cov_uvm_opts.enable_uvm = true;
  }
  if (in.enable_uvm_2020) {
    cov_uvm_opts.enable_uvm_2020 = true;
  }
  if (in.enable_uvm_ms) {
    cov_uvm_opts.enable_uvm_ms = true;
  }
  if (in.uvm_home.has_value() && !cov_uvm_opts.uvm_home.has_value()) {
    cov_uvm_opts.uvm_home = in.uvm_home;
  }
  if (cov_uvm_opts.uvm_home.has_value()) {
    cov_uvm_opts.uvm_home = ResolveCliPath(in.cli_cwd, cov_uvm_opts.uvm_home->string());
  }
  if (in.compat_code_cov) {
    cov_uvm_opts.code_cov = true;
  }
  if (cov_uvm_opts.code_cov_json_path.has_value()) {
    cov_uvm_opts.code_cov_json_path =
        ResolveCliPath(in.cli_cwd, cov_uvm_opts.code_cov_json_path->string());
  }
  if (cov_uvm_opts.ucis_path.has_value()) {
    cov_uvm_opts.ucis_path = ResolveCliPath(in.cli_cwd, cov_uvm_opts.ucis_path->string());
  } else if (in.compat_cm_dir.has_value() || in.compat_cm_name.has_value() ||
             in.compat_cov_test.has_value()) {
    const std::filesystem::path dir = in.compat_cm_dir.has_value()
                                          ? ResolveCliPath(in.cli_cwd, *in.compat_cm_dir)
                                          : in.cli_cwd.value_or(std::filesystem::path("."));
    std::string name = in.compat_cm_name.value_or(in.compat_cov_test.value_or("coverage"));
    if (!svpp::base::ToLowerAscii(name).ends_with(".xml")) {
      name += ".xml";
    }
    cov_uvm_opts.ucis_path = dir / name;
    cov_uvm_opts.code_cov = true;
  }
}

std::string ResolveJunitTestName(const ParsedInputs& in,
                                 const std::optional<std::filesystem::path>& first_user_file) {
  for (const std::string& pa : in.plusargs) {
    constexpr std::string_view kUvmTest = "UVM_TESTNAME=";
    if (pa.starts_with(kUvmTest) && pa.size() > kUvmTest.size()) {
      return pa.substr(kUvmTest.size());
    }
  }
  if (first_user_file.has_value() && !first_user_file->stem().empty()) {
    return first_user_file->stem().string();
  }
  if (in.comp_opts.top_module.has_value() && !in.comp_opts.top_module->empty()) {
    return *in.comp_opts.top_module;
  }
  if (!in.files.empty() && !in.files.front().stem().empty()) {
    return in.files.front().stem().string();
  }
  return "svpp";
}

void PopulateRawArgvWithPlusargs(int argc, char** argv, svpp::sim::RunOptions& run_opts) {
  run_opts.raw_argv.reserve(static_cast<size_t>(argc) + run_opts.plusargs.size());
  for (int a = 0; a < argc; ++a) {
    run_opts.raw_argv.emplace_back(argv[a]);
  }
  for (const std::string& pa : run_opts.plusargs) {
    const std::string plus_token = "+" + pa;
    if (std::ranges::find(run_opts.raw_argv, plus_token) == run_opts.raw_argv.end()) {
      run_opts.raw_argv.push_back(plus_token);
    }
  }
}

void SetProcessEnvVar(const char* name, const char* value) {
#ifdef _WIN32
  (void)::_putenv_s(name, value);
#else
  (void)::setenv(name, value, 1);
#endif
}

}  // namespace svpp::cli
