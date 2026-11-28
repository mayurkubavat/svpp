// =============================================================================
// apps/svl/main.cpp — Unified Pure-C++23 `svl` Command-Line Interface (`v0.8.0`)
// =============================================================================
//
// Default mode is headless CLI simulation (`svl [options] <file.sv>...`).
// Subcommands:
//   svl inspect     <file.sv|trace.vcd> ...  — Seam 1: InspectState (`svl.evidence/1`)
//   svl cone        <file.sv> --signal ...   — Seam 2: ActiveDriverCone (`svl.evidence/1`)
//   svl x-origin    <file.sv> --signal ...   — Seam 3: FindXOrigin (`svl.evidence/1`)
//   svl wave-window <file.sv|trace.vcd> ...  — Seam 4: QueryWaveWindow (`svl.evidence/1`)
//   svl diff-traces <lhs> <rhs> ...          — Seam 5: DiffTraces (`svl.evidence/1`)
//   svl diagnose    <file.sv> ...            — Local loopback Ollama grounded diagnosis
//   svl cosim       <dut.sv> ...             — Lockstep co-sim & XGuard verification
//   svl cocotb      <file.sv>... --module M  — Real Python `@cocotb.test()` execution via VPI
//   svl cov-merge   <a.xml> <b.xml> -o out   — Merge UCIS XML coverage databases
//   svl cov-report  <db.xml> [--json]        — Summarize UCIS XML coverage database
//   svl mcp         [--ui-bridge-dir <dir>]  — 28-tool stdio JSON-RPC 2.0 MCP server
//   svl -gui        [file.sv]                — Launch native SVL Studio GUI host
//
// Exit codes (stable contract):
//   0 = success
//   1 = runtime simulation error / `$fatal`
//   2 = invalid CLI usage / unknown option
//   3 = compile / elaboration error
//   4 = unsupported LRM construct (e.g. `rand`/`covergroup` in `--sim-only` builds/mode)
//   5 = reached `--max-time` with `--strict-time-limit`
// =============================================================================

#include <fmt/format.h>
#include <yyjson.h>

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "svl/ai/ollama.hpp"
#include "svl/base/error.hpp"
#include "svl/dpi/dpi.hpp"
#include "svl/frontend/lower.hpp"
#include "svl/mcp/server.hpp"
#include "svl/query/query.hpp"
#include "svl/sc/cosim.hpp"
#include "svl/sim/kernel.hpp"
#include "svl/vpi/vpi.hpp"
#include "svl/wavedb/wavedb.hpp"
#ifdef SVL_HAS_CRAVE
#include "svl/crave/crave_solver.hpp"
#endif
#ifdef SVL_HAS_FC4SC
#include "svl/fc4sc/fc4sc_collector.hpp"
#endif
#ifdef SVL_HAS_LP
#include "svl/lp/lp_engine.hpp"
#endif

namespace {

constexpr std::string_view kSvlVersion = "0.8.0";

void PrintHelp() {
  fmt::print(
      "svl {} (pure C++23 IEEE 1800-2023 SystemVerilog & IEEE 1666 SystemC simulator)\n"
      "\n"
      "Usage:\n"
      "  svl [options] <file.sv>...\n"
      "  svl inspect     [options] <file.sv|trace.vcd>\n"
      "  svl cone        [options] <file.sv> --signal <path>\n"
      "  svl x-origin    [options] <file.sv> --signal <path>\n"
      "  svl wave-window [options] <file.sv|trace.vcd>\n"
      "  svl diff-traces [options] <lhs.vcd|lhs.sv> <rhs.vcd|rhs.sv>\n"
      "  svl diagnose    [options] <file.sv>\n"
      "  svl cosim       [options] <dut.sv> [--ref <ref.sv|ref.vcd>]\n"
      "  svl cocotb      [options] <file.sv>... --module <py_mod>\n"
      "  svl cov-merge   <in1.xml> [in2.xml ...] -o <out.xml>\n"
      "  svl cov-report  <db.xml> [--json]\n"
      "  svl mcp         [--ui-bridge-dir <dir>] [--sim-only]\n"
      "  svl -gui        [file.sv]\n"
      "\n"
      "Simulation Options:\n"
      "  --top <module>          Select explicit top module\n"
      "  -f <filelist>           Read options/files (relative to CWD)\n"
      "  -F <filelist>           Read options/files (relative to filelist dir)\n"
      "  -I <dir>, +incdir+<dir> Add include search directory\n"
      "  -D <K[=V]>, +define+... Define preprocessor macro\n"
      "  -G <NAME=VAL>           Override top-level parameter\n"
      "  -sv_lib <path>          Load compiled DPI-C shared library (.dylib/.so)\n"
      "  --vpi <path>            Load compiled VPI plugin (.dylib/.so)\n"
      "  --sim-only              Disable CRV & functional coverage (exit 4 on rand/covergroup)\n"
      "  --seed <N>              Deterministic PRNG seed for CRAVE CRV (default: 1)\n"
      "  --solver z3|cudd        CRAVE constraint solver backend (default: z3)\n"
      "  --cov-out <ucis.xml>    Write UCIS XML functional coverage database\n"
      "  --upf <file.upf>        Load IEEE 1801 UPF 3.1 low-power intent (Flow A)\n"
      "  --lp-lint off|warn|error  Static UPF sign-off lint mode (default: warn)\n"
      "  --lp-corrupt x|flip|scramble|jitter|zero|one  Power-down corruption (default: x)\n"
      "  --lp-seed <N>           Deterministic PRNG seed for UPF scramble/jitter\n"
      "  --lp-ucis <file.xml>    Write UCIS XML PST coverage database\n"
      "  --backend scalar|parallel  Execution backend (default: scalar)\n"
      "  --threads <N>           Worker threads for parallel backend (default: 4)\n"
      "  --max-time <T>          Stop simulation at time T\n"
      "  --strict-time-limit     Exit with code 5 if --max-time is reached\n"
      "  --vcd <path>            Write IEEE 1364 VCD waveform to <path>\n"
      "  --json                  Emit structured JSON result (`svl.run/1`)\n"
      "  --stats-json            Emit structured design/run stats (`svl.stats/1`)\n"
      "  -gui, --gui             Launch SVL Studio GUI workbench\n"
      "  -V, --version           Print version and exit\n"
      "  -h, --help              Print this help and exit\n",
      kSvlVersion);
}

std::string WriteMut(yyjson_mut_doc* doc) {
  size_t len = 0;
  char* raw = yyjson_mut_write(doc, YYJSON_WRITE_NOFLAG, &len);
  std::string out(raw != nullptr ? raw : "{}", raw != nullptr ? len : 2);
  std::free(raw);
  yyjson_mut_doc_free(doc);
  return out;
}

std::string FormatRunJson(const svl::sim::RunResult& res, std::string_view backend_name) {
  yyjson_mut_doc* doc = yyjson_mut_doc_new(nullptr);
  yyjson_mut_val* root = yyjson_mut_obj(doc);
  yyjson_mut_doc_set_root(doc, root);

  yyjson_mut_obj_add_str(doc, root, "schema", "svl.run/1");
  yyjson_mut_obj_add_str(doc, root, "status", "ok");
  yyjson_mut_obj_add_strncpy(doc, root, "backend", backend_name.data(), backend_name.size());
  yyjson_mut_obj_add_uint(doc, root, "end_time", res.end_time);
  yyjson_mut_obj_add_uint(doc, root, "delta_count", res.delta_count);
  yyjson_mut_obj_add_uint(doc, root, "wall_us", res.wall_us);
  yyjson_mut_obj_add_bool(doc, root, "finished", res.finished_by_system_task);
  yyjson_mut_obj_add_bool(doc, root, "hit_time_limit", res.hit_time_limit);
  yyjson_mut_obj_add_strncpy(doc, root, "stdout", res.stdout_text.data(), res.stdout_text.size());
  return WriteMut(doc);
}

std::string FormatStatsJson(const svl::ir::SimDesign& design, const svl::sim::RunResult& res,
                            std::string_view backend_name) {
  yyjson_mut_doc* doc = yyjson_mut_doc_new(nullptr);
  yyjson_mut_val* root = yyjson_mut_obj(doc);
  yyjson_mut_doc_set_root(doc, root);

  yyjson_mut_obj_add_str(doc, root, "schema", "svl.stats/1");
  yyjson_mut_obj_add_strncpy(doc, root, "version", kSvlVersion.data(), kSvlVersion.size());
  yyjson_mut_obj_add_strncpy(doc, root, "backend", backend_name.data(), backend_name.size());
  yyjson_mut_obj_add_uint(doc, root, "scopes", design.scopes.size());
  yyjson_mut_obj_add_uint(doc, root, "signals", design.signals.size());
  yyjson_mut_obj_add_uint(doc, root, "arrays", design.arrays.size());
  yyjson_mut_obj_add_uint(doc, root, "nets", design.nets.size());
  yyjson_mut_obj_add_uint(doc, root, "processes", design.processes.size());
  yyjson_mut_obj_add_uint(doc, root, "subprograms", design.subprograms.size());
  yyjson_mut_obj_add_uint(doc, root, "dpi_exports", design.dpi_exports.size());
  yyjson_mut_obj_add_uint(doc, root, "concurrent_assertions", design.assertions.size());
  yyjson_mut_obj_add_uint(doc, root, "assertions_passed", res.assertions_passed);
  yyjson_mut_obj_add_uint(doc, root, "assertions_failed", res.assertions_failed);
  yyjson_mut_obj_add_uint(doc, root, "assertions_vacuous", res.assertions_vacuous);
  yyjson_mut_obj_add_uint(doc, root, "assertions_covered", res.assertions_covered);
  yyjson_mut_obj_add_uint(doc, root, "illegal_bin_hits", res.illegal_bin_hits.size());
  yyjson_mut_obj_add_uint(doc, root, "power_events", res.power_events.size());
  yyjson_mut_obj_add_uint(doc, root, "pst_transitions", res.pst_transitions.size());
  yyjson_mut_obj_add_uint(doc, root, "end_time", res.end_time);
  yyjson_mut_obj_add_uint(doc, root, "delta_count", res.delta_count);
  yyjson_mut_obj_add_uint(doc, root, "wall_us", res.wall_us);
  yyjson_mut_obj_add_bool(doc, root, "finished", res.finished_by_system_task);
  yyjson_mut_obj_add_bool(doc, root, "hit_time_limit", res.hit_time_limit);
  return WriteMut(doc);
}

std::string FormatErrorJson(const svl::Error& err) {
  yyjson_mut_doc* doc = yyjson_mut_doc_new(nullptr);
  yyjson_mut_val* root = yyjson_mut_obj(doc);
  yyjson_mut_doc_set_root(doc, root);

  yyjson_mut_obj_add_str(doc, root, "schema", "svl.error/1");
  const std::string_view code = svl::ErrorCodeName(err.code);
  yyjson_mut_obj_add_strncpy(doc, root, "code", code.data(), code.size());
  yyjson_mut_obj_add_strncpy(doc, root, "message", err.message.data(), err.message.size());
  return WriteMut(doc);
}

void ParseKeyValue(std::string_view kv, std::unordered_map<std::string, std::string>& out) {
  const size_t eq = kv.find('=');
  if (eq == std::string_view::npos) {
    out.insert_or_assign(std::string(kv), "1");
  } else {
    out.insert_or_assign(std::string(kv.substr(0, eq)), std::string(kv.substr(eq + 1)));
  }
}

struct ParsedInputs {
  svl::frontend::CompileOptions comp_opts;
  std::vector<std::filesystem::path> files;
  std::vector<std::filesystem::path> sv_libs;
  std::vector<std::filesystem::path> vpi_libs;
  std::optional<std::filesystem::path> upf_path;
  std::string lp_lint_str = "warn";
  std::string lp_corrupt_str = "x";
  uint64_t lp_seed = 0x5EED1801ULL;
  std::optional<std::filesystem::path> lp_ucis_path;
};

svl::Result<std::unique_ptr<svl::sim::PowerIntentEngine>> MakePowerEngineIfConfigured(
    const ParsedInputs& in) {
  if (!in.upf_path.has_value()) {
    return std::unique_ptr<svl::sim::PowerIntentEngine>{};
  }
#ifdef SVL_HAS_LP
  const auto lint_mode = svl::lp::ParseLpLintMode(in.lp_lint_str);
  if (!lint_mode.has_value()) {
    return std::unexpected(svl::Error::Make(
        svl::ErrorCode::kInvalidOption,
        fmt::format("invalid --lp-lint '{}' (expected off|warn|error)", in.lp_lint_str)));
  }
  const auto corrupt_pol = svl::lp::ParseLpCorruptPolicy(in.lp_corrupt_str);
  if (!corrupt_pol.has_value()) {
    return std::unexpected(svl::Error::Make(
        svl::ErrorCode::kInvalidOption,
        fmt::format("invalid --lp-corrupt '{}' (expected x|flip|scramble|jitter|zero|one)",
                    in.lp_corrupt_str)));
  }
  svl::sim::LpOptions opts;
  opts.upf_path = *in.upf_path;
  opts.lint_mode = *lint_mode;
  opts.corrupt_policy = *corrupt_pol;
  opts.seed = in.lp_seed;
  if (in.lp_ucis_path.has_value()) {
    opts.ucis_out = *in.lp_ucis_path;
  }
  return svl::lp::CreateLpEngine(std::move(opts));
#else
  return std::unexpected(
      svl::Error::Make(svl::ErrorCode::kUnsupportedConstruct,
                       "--upf requires UPF low-power support (built with SVL_ENABLE_LP=OFF)"));
#endif
}

svl::Status ParseFilelist(const std::filesystem::path& fl_path, bool relative_to_filelist,
                          ParsedInputs& out, uint32_t depth = 0) {
  if (depth > 16u) {
    return std::unexpected(
        svl::Error::Make(svl::ErrorCode::kInvalidOption, "nested filelist depth limit exceeded"));
  }
  std::ifstream in(fl_path);
  if (!in.is_open()) {
    return std::unexpected(svl::Error::Make(
        svl::ErrorCode::kIo, fmt::format("failed to open filelist '{}'", fl_path.string())));
  }
  const std::filesystem::path base_dir =
      relative_to_filelist ? fl_path.parent_path() : std::filesystem::current_path();

  auto resolve_path = [&](std::string_view raw) -> std::filesystem::path {
    std::filesystem::path p(raw);
    if (p.is_relative() && !base_dir.empty()) {
      return base_dir / p;
    }
    return p;
  };

  std::ostringstream ss;
  ss << in.rdbuf();
  const std::string content = ss.str();

  // Strip `//`, `#`, and `/* ... */` comments while tokenizing whitespace-separated entries.
  std::vector<std::string> tokens;
  size_t i = 0;
  const size_t n = content.size();
  while (i < n) {
    while (i < n && std::isspace(static_cast<unsigned char>(content[i])) != 0) {
      ++i;
    }
    if (i >= n) {
      break;
    }
    if (content[i] == '#' || (content[i] == '/' && i + 1 < n && content[i + 1] == '/')) {
      while (i < n && content[i] != '\n') {
        ++i;
      }
      continue;
    }
    if (content[i] == '/' && i + 1 < n && content[i + 1] == '*') {
      i += 2;
      while (i + 1 < n && !(content[i] == '*' && content[i + 1] == '/')) {
        ++i;
      }
      i = std::min(n, i + 2);
      continue;
    }
    std::string tok;
    if (content[i] == '"' || content[i] == '\'') {
      const char q = content[i++];
      while (i < n && content[i] != q) {
        tok.push_back(content[i++]);
      }
      if (i < n) {
        ++i;
      }
    } else {
      while (i < n && std::isspace(static_cast<unsigned char>(content[i])) == 0) {
        if (content[i] == '/' && i + 1 < n && (content[i + 1] == '/' || content[i + 1] == '*')) {
          break;
        }
        tok.push_back(content[i++]);
      }
    }
    if (!tok.empty()) {
      tokens.push_back(std::move(tok));
    }
  }

  for (size_t t = 0; t < tokens.size(); ++t) {
    const std::string_view arg = tokens[t];
    if (arg == "-f" && t + 1 < tokens.size()) {
      SVL_RETURN_IF_ERROR(ParseFilelist(resolve_path(tokens[++t]), false, out, depth + 1));
    } else if (arg == "-F" && t + 1 < tokens.size()) {
      SVL_RETURN_IF_ERROR(ParseFilelist(resolve_path(tokens[++t]), true, out, depth + 1));
    } else if (arg == "-I" && t + 1 < tokens.size()) {
      out.comp_opts.include_dirs.push_back(resolve_path(tokens[++t]));
    } else if (arg.starts_with("+incdir+")) {
      std::string_view rest = arg.substr(8);
      while (!rest.empty()) {
        const size_t plus = rest.find('+');
        const std::string_view part =
            (plus == std::string_view::npos) ? rest : rest.substr(0, plus);
        if (!part.empty()) {
          out.comp_opts.include_dirs.push_back(resolve_path(part));
        }
        if (plus == std::string_view::npos) {
          break;
        }
        rest = rest.substr(plus + 1);
      }
    } else if (arg == "-D" && t + 1 < tokens.size()) {
      ParseKeyValue(tokens[++t], out.comp_opts.defines);
    } else if (arg.starts_with("-D") && arg.size() > 2) {
      ParseKeyValue(arg.substr(2), out.comp_opts.defines);
    } else if (arg.starts_with("+define+")) {
      ParseKeyValue(arg.substr(8), out.comp_opts.defines);
    } else if (arg == "-G" && t + 1 < tokens.size()) {
      ParseKeyValue(tokens[++t], out.comp_opts.param_overrides);
    } else if (arg == "--top" && t + 1 < tokens.size()) {
      out.comp_opts.top_module = tokens[++t];
    } else if (arg == "-sv_lib" && t + 1 < tokens.size()) {
      out.sv_libs.push_back(resolve_path(tokens[++t]));
    } else if (arg == "--vpi" && t + 1 < tokens.size()) {
      out.vpi_libs.push_back(resolve_path(tokens[++t]));
    } else if (!arg.empty() && arg[0] != '-' && arg[0] != '+') {
      out.files.push_back(resolve_path(arg));
    }
  }
  return svl::OkStatus();
}

struct RecordedSim {
  svl::ir::SimDesign design;
  svl::wavedb::WaveDb wavedb;
  svl::sim::RunResult run_result;
};

svl::Result<RecordedSim> CompileAndRecord(const ParsedInputs& in,
                                          std::optional<uint64_t> max_time) {
  SVL_ASSIGN_OR_RETURN(svl::ir::SimDesign design,
                       svl::frontend::CompileFiles(in.files, in.comp_opts));
  svl::sim::RunOptions ropts;
  ropts.max_time = max_time;

  RecordedSim out;
  out.design = std::move(design);
  svl::wavedb::WaveDbRecorder rec(out.wavedb, out.design);
  svl::sim::Kernel kernel(out.design, ropts);

  SVL_ASSIGN_OR_RETURN(std::unique_ptr<svl::sim::PowerIntentEngine> lp_engine,
                       MakePowerEngineIfConfigured(in));
  if (lp_engine != nullptr) {
    kernel.SetPowerIntentEngine(lp_engine.get());
  }

  svl::dpi::DpiRuntime dpi;
  if (!in.sv_libs.empty()) {
    for (const auto& lib : in.sv_libs) {
      SVL_RETURN_IF_ERROR(dpi.LoadLibrary(lib));
    }
    dpi.Attach(out.design, kernel);
  }

  rec.CaptureInitial(kernel.State());
  kernel.SetPhaseHook(&rec);
  SVL_ASSIGN_OR_RETURN(out.run_result, kernel.Run());
  return out;
}

svl::Result<svl::wavedb::WaveDb> LoadWaveDbFromPath(const std::filesystem::path& p,
                                                    const svl::frontend::CompileOptions& copts,
                                                    std::optional<uint64_t> max_time) {
  if (p.extension() == ".vcd") {
    return svl::wavedb::WaveDb::LoadVcd(p);
  }
  ParsedInputs pi;
  pi.comp_opts = copts;
  pi.files.push_back(p);
  SVL_ASSIGN_OR_RETURN(RecordedSim rec, CompileAndRecord(pi, max_time));
  return std::move(rec.wavedb);
}

bool TryConsumeCommonOption(int argc, char** argv, int& i, ParsedInputs& in,
                            std::optional<uint64_t>& max_time, svl::Status& err_out) {
  const std::string_view arg(argv[i]);
  if (arg == "--top" && i + 1 < argc) {
    in.comp_opts.top_module = argv[++i];
    return true;
  }
  if (arg == "-f" && i + 1 < argc) {
    err_out = ParseFilelist(argv[++i], false, in);
    return true;
  }
  if (arg == "-F" && i + 1 < argc) {
    err_out = ParseFilelist(argv[++i], true, in);
    return true;
  }
  if (arg == "-I" && i + 1 < argc) {
    in.comp_opts.include_dirs.emplace_back(argv[++i]);
    return true;
  }
  if (arg.starts_with("+incdir+")) {
    in.comp_opts.include_dirs.emplace_back(arg.substr(8));
    return true;
  }
  if (arg == "-D" && i + 1 < argc) {
    ParseKeyValue(argv[++i], in.comp_opts.defines);
    return true;
  }
  if (arg.starts_with("-D") && arg.size() > 2) {
    ParseKeyValue(arg.substr(2), in.comp_opts.defines);
    return true;
  }
  if (arg.starts_with("+define+")) {
    ParseKeyValue(arg.substr(8), in.comp_opts.defines);
    return true;
  }
  if (arg == "-G" && i + 1 < argc) {
    ParseKeyValue(argv[++i], in.comp_opts.param_overrides);
    return true;
  }
  if (arg == "-sv_lib" && i + 1 < argc) {
    in.sv_libs.emplace_back(argv[++i]);
    return true;
  }
  if (arg == "--vpi" && i + 1 < argc) {
    in.vpi_libs.emplace_back(argv[++i]);
    return true;
  }
  if (arg == "--max-time" && i + 1 < argc) {
    max_time = std::strtoull(argv[++i], nullptr, 10);
    return true;
  }
  if (arg == "--upf" && i + 1 < argc) {
    in.upf_path = argv[++i];
    return true;
  }
  if (arg.starts_with("--upf=")) {
    in.upf_path = std::string(arg.substr(6));
    return true;
  }
  if (arg == "--lp-lint" && i + 1 < argc) {
    in.lp_lint_str = argv[++i];
    return true;
  }
  if (arg.starts_with("--lp-lint=")) {
    in.lp_lint_str = std::string(arg.substr(10));
    return true;
  }
  if (arg == "--lp-corrupt" && i + 1 < argc) {
    in.lp_corrupt_str = argv[++i];
    return true;
  }
  if (arg.starts_with("--lp-corrupt=")) {
    in.lp_corrupt_str = std::string(arg.substr(13));
    return true;
  }
  if (arg == "--lp-seed" && i + 1 < argc) {
    in.lp_seed = std::strtoull(argv[++i], nullptr, 10);
    return true;
  }
  if (arg.starts_with("--lp-seed=")) {
    in.lp_seed = std::strtoull(std::string(arg.substr(10)).c_str(), nullptr, 10);
    return true;
  }
  if (arg == "--lp-ucis" && i + 1 < argc) {
    in.lp_ucis_path = argv[++i];
    return true;
  }
  if (arg.starts_with("--lp-ucis=")) {
    in.lp_ucis_path = std::string(arg.substr(10));
    return true;
  }
  return false;
}

int HandleEvidenceSubcommand(std::string_view subcmd, int argc, char** argv) {
  ParsedInputs in;
  std::optional<uint64_t> max_time;
  std::optional<uint64_t> query_time;
  std::string signal_path;
  std::string glob_query = "*";
  uint64_t t_start = 0;
  std::optional<uint64_t> t_end;
  uint32_t max_depth = 6;
  size_t max_items = 64;
  size_t budget_bytes = svl::wavedb::kDefaultBudgetBytes;
  bool fail_on_diff = false;

  for (int i = 2; i < argc; ++i) {
    svl::Status st = svl::OkStatus();
    if (TryConsumeCommonOption(argc, argv, i, in, max_time, st)) {
      if (!st.has_value()) {
        fmt::print(stderr, "{}\n", st.error().Format());
        return static_cast<int>(st.error().CliExitCode());
      }
      continue;
    }
    const std::string_view arg(argv[i]);
    if ((arg == "--time" || arg == "-t") && i + 1 < argc) {
      query_time = std::strtoull(argv[++i], nullptr, 10);
    } else if ((arg == "--signal" || arg == "-s") && i + 1 < argc) {
      signal_path = argv[++i];
    } else if ((arg == "--query" || arg == "-q") && i + 1 < argc) {
      glob_query = argv[++i];
    } else if (arg == "--start" && i + 1 < argc) {
      t_start = std::strtoull(argv[++i], nullptr, 10);
    } else if (arg == "--end" && i + 1 < argc) {
      t_end = std::strtoull(argv[++i], nullptr, 10);
    } else if (arg == "--max-depth" && i + 1 < argc) {
      max_depth = static_cast<uint32_t>(std::strtoul(argv[++i], nullptr, 10));
    } else if ((arg == "--max-signals" || arg == "--max-transitions" || arg == "--max-diffs") &&
               i + 1 < argc) {
      max_items = static_cast<size_t>(std::strtoull(argv[++i], nullptr, 10));
    } else if (arg == "--budget" && i + 1 < argc) {
      budget_bytes = static_cast<size_t>(std::strtoull(argv[++i], nullptr, 10));
    } else if (arg == "--fail-on-diff") {
      fail_on_diff = true;
    } else if (!arg.empty() && arg[0] == '-') {
      fmt::print(stderr, "error: unknown option '{}' for 'svl {}'\n", arg, subcmd);
      return static_cast<int>(svl::ExitCode::kUsage);
    } else {
      in.files.emplace_back(arg);
    }
  }

  if (subcmd == "diff-traces") {
    if (in.files.size() < 2u) {
      fmt::print(stderr, "usage: svl diff-traces <lhs.vcd|lhs.sv> <rhs.vcd|rhs.sv> [options]\n");
      return static_cast<int>(svl::ExitCode::kUsage);
    }
    auto lhs = LoadWaveDbFromPath(in.files[0], in.comp_opts, max_time);
    if (!lhs.has_value()) {
      fmt::print(stderr, "{}\n", lhs.error().Format());
      return static_cast<int>(lhs.error().CliExitCode());
    }
    auto rhs = LoadWaveDbFromPath(in.files[1], in.comp_opts, max_time);
    if (!rhs.has_value()) {
      fmt::print(stderr, "{}\n", rhs.error().Format());
      return static_cast<int>(rhs.error().CliExitCode());
    }
    const auto pkt = svl::wavedb::WaveDb::DiffTraces(*lhs, *rhs, glob_query, max_items);
    fmt::print("{}\n", pkt.ToJson(budget_bytes));
    if (fail_on_diff && pkt.first_divergence_time.has_value()) {
      return 1;
    }
    return 0;
  }

  if (in.files.empty()) {
    fmt::print(stderr, "error: 'svl {}' requires at least one input file\n", subcmd);
    return static_cast<int>(svl::ExitCode::kUsage);
  }

  svl::wavedb::WaveDb db;
  if (in.files.size() == 1u && in.files[0].extension() == ".vcd") {
    auto loaded = svl::wavedb::WaveDb::LoadVcd(in.files[0]);
    if (!loaded.has_value()) {
      fmt::print(stderr, "{}\n", loaded.error().Format());
      return static_cast<int>(loaded.error().CliExitCode());
    }
    db = std::move(*loaded);
  } else {
    auto rec = CompileAndRecord(in, max_time);
    if (!rec.has_value()) {
      fmt::print(stderr, "{}\n", rec.error().Format());
      return static_cast<int>(rec.error().CliExitCode());
    }
    db = std::move(rec->wavedb);
  }

  const uint64_t t = query_time.value_or(db.MaxTime());
  if (subcmd == "inspect") {
    const auto pkt = db.InspectState(t, glob_query, max_items);
    fmt::print("{}\n", pkt.ToJson(budget_bytes));
    return 0;
  }
  if (subcmd == "wave-window") {
    const auto pkt =
        db.QueryWaveWindow(glob_query, t_start, t_end.value_or(db.MaxTime()), max_items);
    fmt::print("{}\n", pkt.ToJson(budget_bytes));
    return 0;
  }
  if (signal_path.empty()) {
    fmt::print(stderr, "error: 'svl {}' requires --signal <path>\n", subcmd);
    return static_cast<int>(svl::ExitCode::kUsage);
  }
  if (subcmd == "cone") {
    const auto pkt = db.ActiveDriverCone(signal_path, t, max_depth);
    fmt::print("{}\n", pkt.ToJson(budget_bytes));
    return 0;
  }
  const auto pkt = db.FindXOrigin(signal_path, t, max_depth);
  fmt::print("{}\n", pkt.ToJson(budget_bytes));
  return 0;
}

int HandleDiagnoseSubcommand(int argc, char** argv) {
  ParsedInputs in;
  std::optional<uint64_t> max_time;
  std::optional<uint64_t> query_time;
  std::string signal_path;
  std::string question;
  svl::ai::OllamaEndpoint endpoint;
  svl::ai::ModelRouter router;
  bool require_ollama = false;

  for (int i = 2; i < argc; ++i) {
    svl::Status st = svl::OkStatus();
    if (TryConsumeCommonOption(argc, argv, i, in, max_time, st)) {
      if (!st.has_value()) {
        fmt::print(stderr, "{}\n", st.error().Format());
        return static_cast<int>(st.error().CliExitCode());
      }
      continue;
    }
    const std::string_view arg(argv[i]);
    if ((arg == "--signal" || arg == "-s") && i + 1 < argc) {
      signal_path = argv[++i];
    } else if ((arg == "--time" || arg == "-t") && i + 1 < argc) {
      query_time = std::strtoull(argv[++i], nullptr, 10);
    } else if ((arg == "--question" || arg == "-q") && i + 1 < argc) {
      question = argv[++i];
    } else if (arg == "--ollama-host" && i + 1 < argc) {
      endpoint.host = argv[++i];
    } else if (arg == "--ollama-port" && i + 1 < argc) {
      endpoint.port = static_cast<uint16_t>(std::strtoul(argv[++i], nullptr, 10));
    } else if (arg == "--model" && i + 1 < argc) {
      router.fast_override = argv[++i];
      router.coder_override = router.fast_override;
    } else if (arg == "--require-ollama") {
      require_ollama = true;
    } else if (!arg.empty() && arg[0] == '-') {
      fmt::print(stderr, "error: unknown option '{}' for 'svl diagnose'\n", arg);
      return static_cast<int>(svl::ExitCode::kUsage);
    } else {
      in.files.emplace_back(arg);
    }
  }

  if (in.files.empty()) {
    fmt::print(stderr, "usage: svl diagnose <file.sv> [--signal <path>] [--time <T>]\n");
    return static_cast<int>(svl::ExitCode::kUsage);
  }
  auto rec = CompileAndRecord(in, max_time);
  if (!rec.has_value()) {
    fmt::print(stderr, "{}\n", rec.error().Format());
    return static_cast<int>(rec.error().CliExitCode());
  }

  const uint64_t t = query_time.value_or(rec->wavedb.MaxTime());
  svl::wavedb::EvidencePacket pkt;
  if (!signal_path.empty()) {
    pkt = rec->wavedb.FindXOrigin(signal_path, t);
  } else {
    const svl::query::TraceIndex idx(rec->wavedb);
    if (const auto xhit = idx.FindFirstX("*"); xhit.has_value()) {
      pkt = rec->wavedb.FindXOrigin(xhit->path, t);
    } else {
      pkt = rec->wavedb.InspectState(t, "*");
    }
  }

  svl::ai::AiCompanion companion(endpoint, router);
  auto diag = companion.DiagnoseFromEvidence(pkt, question);
  yyjson_mut_doc* doc = yyjson_mut_doc_new(nullptr);
  yyjson_mut_val* root = yyjson_mut_obj(doc);
  yyjson_mut_doc_set_root(doc, root);
  yyjson_mut_obj_add_str(doc, root, "schema", "svl.diagnose/1");
  const std::string ev_json = pkt.ToJson();
  if (yyjson_doc* edoc = yyjson_read(ev_json.data(), ev_json.size(), 0); edoc != nullptr) {
    yyjson_mut_obj_add_val(doc, root, "evidence",
                           yyjson_val_mut_copy(doc, yyjson_doc_get_root(edoc)));
    yyjson_doc_free(edoc);
  }
  if (diag.has_value()) {
    yyjson_mut_obj_add_str(doc, root, "status", "ok");
    yyjson_mut_obj_add_strncpy(doc, root, "model", diag->selection.resolved.data(),
                               diag->selection.resolved.size());
    yyjson_mut_obj_add_strncpy(doc, root, "analysis", diag->analysis.data(), diag->analysis.size());
    fmt::print("{}\n", WriteMut(doc));
    return 0;
  }
  yyjson_mut_obj_add_str(doc, root, "status", "evidence_only");
  yyjson_mut_obj_add_strncpy(doc, root, "ollama_error", diag.error().message.data(),
                             diag.error().message.size());
  yyjson_mut_obj_add_strncpy(doc, root, "analysis", pkt.summary.data(), pkt.summary.size());
  fmt::print("{}\n", WriteMut(doc));
  return require_ollama ? 1 : 0;
}

class WaveDbRefAdapter final : public svl::sc::ScModelAdapter {
 public:
  explicit WaveDbRefAdapter(const svl::wavedb::WaveDb& ref_db) : ref_db_(ref_db) {}
  void WritePort(std::string_view /*sc_port*/, const svl::Logic4& /*value*/) override {}
  void AdvanceTo(uint64_t target_time) override { cur_time_ = target_time; }
  std::optional<svl::Logic4> ReadPort(std::string_view sc_port) const override {
    if (const auto tv = ref_db_.ValueAtPath(sc_port, cur_time_); tv.has_value()) {
      return tv->value;
    }
    return std::nullopt;
  }

 private:
  const svl::wavedb::WaveDb& ref_db_;
  uint64_t cur_time_ = 0;
};

int HandleCosimSubcommand(int argc, char** argv) {
  ParsedInputs in;
  std::optional<uint64_t> max_time;
  std::optional<std::filesystem::path> ref_path;
  bool strict_xguard = false;
  std::vector<svl::sc::PortBinding> bindings;

  for (int i = 2; i < argc; ++i) {
    svl::Status st = svl::OkStatus();
    if (TryConsumeCommonOption(argc, argv, i, in, max_time, st)) {
      if (!st.has_value()) {
        fmt::print(stderr, "{}\n", st.error().Format());
        return static_cast<int>(st.error().CliExitCode());
      }
      continue;
    }
    const std::string_view arg(argv[i]);
    if (arg == "--ref" && i + 1 < argc) {
      ref_path = argv[++i];
    } else if (arg == "--strict-xguard") {
      strict_xguard = true;
    } else if (arg == "--bind" && i + 1 < argc) {
      // Format: sv_path[:sc_port[:in|out[:2state|4state]]]
      std::string_view spec(argv[++i]);
      std::vector<std::string> parts;
      size_t start = 0;
      while (start <= spec.size()) {
        const size_t colon = spec.find(':', start);
        if (colon == std::string_view::npos) {
          parts.emplace_back(spec.substr(start));
          break;
        }
        parts.emplace_back(spec.substr(start, colon - start));
        start = colon + 1;
      }
      if (!parts.empty() && !parts[0].empty()) {
        svl::sc::PortBinding b;
        b.sv_path = parts[0];
        b.sc_port = (parts.size() > 1 && !parts[1].empty()) ? parts[1] : parts[0];
        b.sv_to_sc = (parts.size() > 2 && parts[2] == "in");
        b.sc_is_2state = !(parts.size() > 3 && parts[3] == "4state");
        bindings.push_back(std::move(b));
      }
    } else if (!arg.empty() && arg[0] == '-') {
      fmt::print(stderr, "error: unknown option '{}' for 'svl cosim'\n", arg);
      return static_cast<int>(svl::ExitCode::kUsage);
    } else {
      in.files.emplace_back(arg);
    }
  }

  if (in.files.empty()) {
    fmt::print(stderr, "usage: svl cosim <dut.sv> [--ref <ref.sv|ref.vcd>] [--bind ...]\n");
    return static_cast<int>(svl::ExitCode::kUsage);
  }
  auto design = svl::frontend::CompileFiles(in.files, in.comp_opts);
  if (!design.has_value()) {
    fmt::print(stderr, "{}\n", design.error().Format());
    return static_cast<int>(design.error().CliExitCode());
  }

  svl::wavedb::WaveDb ref_db;
  if (ref_path.has_value()) {
    auto loaded = LoadWaveDbFromPath(*ref_path, in.comp_opts, max_time);
    if (!loaded.has_value()) {
      fmt::print(stderr, "{}\n", loaded.error().Format());
      return static_cast<int>(loaded.error().CliExitCode());
    }
    ref_db = std::move(*loaded);
  }

  // Auto-bind common top signals when no explicit `--bind` flags are given.
  if (bindings.empty()) {
    for (const svl::ir::SimSignal& s : design->signals) {
      if (!ref_path.has_value() || ref_db.FindSignal(s.full_path).has_value()) {
        bindings.push_back(svl::sc::PortBinding{
            .sv_path = s.full_path,
            .sc_port = s.full_path,
            .width = s.width,
            .sv_to_sc = false,
            .sc_is_2state = true,
        });
      }
    }
  } else {
    for (auto& b : bindings) {
      if (const auto sid = design->FindSignal(b.sv_path); sid.has_value()) {
        b.width = design->signals[sid->Index()].width;
      }
    }
  }

  WaveDbRefAdapter adapter(ref_db);
  svl::sc::CosimCoordinator coord(
      *design, adapter, std::move(bindings),
      strict_xguard ? svl::sc::XGuardMode::kStrictError : svl::sc::XGuardMode::kWarnAndCoerceZero);
  svl::sim::RunOptions ropts;
  ropts.max_time = max_time;
  auto rep = coord.Run(ropts);
  if (!rep.has_value()) {
    fmt::print(stderr, "{}\n", rep.error().Format());
    return static_cast<int>(rep.error().CliExitCode());
  }

  yyjson_mut_doc* doc = yyjson_mut_doc_new(nullptr);
  yyjson_mut_val* root = yyjson_mut_obj(doc);
  yyjson_mut_doc_set_root(doc, root);
  yyjson_mut_obj_add_str(doc, root, "schema", "svl.cosim/1");
  yyjson_mut_obj_add_bool(doc, root, "equivalent", rep->equivalent);
  yyjson_mut_obj_add_uint(doc, root, "end_time", rep->end_time);
  yyjson_mut_obj_add_uint(doc, root, "x_violation_count", rep->x_violations.size());
  yyjson_mut_val* xarr = yyjson_mut_arr(doc);
  for (const auto& xv : rep->x_violations) {
    yyjson_mut_val* o = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_uint(doc, o, "time", xv.time);
    yyjson_mut_obj_add_strncpy(doc, o, "sv_signal", xv.sv_signal.data(), xv.sv_signal.size());
    yyjson_mut_obj_add_strncpy(doc, o, "sc_port", xv.sc_port.data(), xv.sc_port.size());
    yyjson_mut_obj_add_strncpy(doc, o, "sv_value", xv.sv_value.data(), xv.sv_value.size());
    yyjson_mut_arr_append(xarr, o);
  }
  yyjson_mut_obj_add_val(doc, root, "x_violations", xarr);
  const std::string diff_json = rep->diff_packet.ToJson();
  if (yyjson_doc* ddoc = yyjson_read(diff_json.data(), diff_json.size(), 0); ddoc != nullptr) {
    yyjson_mut_obj_add_val(doc, root, "diff", yyjson_val_mut_copy(doc, yyjson_doc_get_root(ddoc)));
    yyjson_doc_free(ddoc);
  }
  fmt::print("{}\n", WriteMut(doc));
  return 0;
}

int HandleCocotbSubcommand(int argc, char** argv) {
  ParsedInputs in;
  std::optional<uint64_t> max_time;
  std::string py_module;
  std::optional<std::filesystem::path> py_bin;
  std::optional<std::filesystem::path> py_path;
  std::optional<std::filesystem::path> vcd_path;

  for (int i = 2; i < argc; ++i) {
    svl::Status st = svl::OkStatus();
    if (TryConsumeCommonOption(argc, argv, i, in, max_time, st)) {
      if (!st.has_value()) {
        fmt::print(stderr, "{}\n", st.error().Format());
        return static_cast<int>(st.error().CliExitCode());
      }
      continue;
    }
    const std::string_view arg(argv[i]);
    if ((arg == "--module" || arg == "-m") && i + 1 < argc) {
      py_module = argv[++i];
    } else if (arg == "--python" && i + 1 < argc) {
      py_bin = argv[++i];
    } else if (arg == "--pythonpath" && i + 1 < argc) {
      py_path = argv[++i];
    } else if (arg == "--vcd" && i + 1 < argc) {
      vcd_path = argv[++i];
    } else if (!arg.empty() && arg[0] == '-') {
      fmt::print(stderr, "error: unknown option '{}' for 'svl cocotb'\n", arg);
      return static_cast<int>(svl::ExitCode::kUsage);
    } else {
      in.files.emplace_back(arg);
    }
  }

  if (in.files.empty() || py_module.empty()) {
    fmt::print(stderr, "usage: svl cocotb <file.sv>... --module <py_mod> [--pythonpath <dir>]\n");
    return static_cast<int>(svl::ExitCode::kUsage);
  }
  auto env = svl::vpi::DiscoverCocotbEnv(py_bin);
  if (!env.has_value()) {
    fmt::print(stderr, "{}\n", env.error().Format());
    return static_cast<int>(env.error().CliExitCode());
  }
  auto design = svl::frontend::CompileFiles(in.files, in.comp_opts);
  if (!design.has_value()) {
    fmt::print(stderr, "{}\n", design.error().Format());
    return static_cast<int>(design.error().CliExitCode());
  }

  svl::sim::RunOptions ropts;
  ropts.max_time = max_time;
  ropts.vcd_path = vcd_path;
  svl::sim::Kernel kernel(*design, ropts);
  svl::dpi::DpiRuntime dpi;
  if (!in.sv_libs.empty()) {
    for (const auto& lib : in.sv_libs) {
      if (auto st = dpi.LoadLibrary(lib); !st.has_value()) {
        fmt::print(stderr, "{}\n", st.error().Format());
        return static_cast<int>(st.error().CliExitCode());
      }
    }
    dpi.Attach(*design, kernel);
  }

  svl::vpi::VpiSession vpi(*design, kernel);
  if (auto st = vpi.LoadCocotb(*env, py_module, py_path); !st.has_value()) {
    fmt::print(stderr, "{}\n", st.error().Format());
    return static_cast<int>(st.error().CliExitCode());
  }
  auto res = vpi.Run();
  if (!res.has_value()) {
    fmt::print(stderr, "{}\n", res.error().Format());
    return static_cast<int>(res.error().CliExitCode());
  }
  if (!res->stdout_text.empty()) {
    fmt::print("{}", res->stdout_text);
  }
  if (!vpi.VpiLog().empty()) {
    fmt::print("{}", vpi.VpiLog());
  }
  return 0;
}

int HandleCovMergeSubcommand(int argc, char** argv) {
  std::vector<std::string> inputs;
  std::string output;
  for (int i = 2; i < argc; ++i) {
    const std::string_view arg(argv[i]);
    if ((arg == "-o" || arg == "--out") && i + 1 < argc) {
      output = argv[++i];
    } else if (!arg.empty() && arg[0] == '-') {
      fmt::print(stderr, "error: unknown option '{}' for 'svl cov-merge'\n", arg);
      return static_cast<int>(svl::ExitCode::kUsage);
    } else {
      inputs.emplace_back(arg);
    }
  }
  if (inputs.empty() || output.empty()) {
    fmt::print(stderr, "usage: svl cov-merge <in1.xml> [in2.xml ...] -o <out.xml>\n");
    return static_cast<int>(svl::ExitCode::kUsage);
  }
#ifdef SVL_HAS_FC4SC
  auto st = svl::fc4sc_adapter::MergeUcisCoverageFiles(inputs, output);
  if (!st.has_value()) {
    fmt::print(stderr, "{}\n", st.error().Format());
    return static_cast<int>(st.error().CliExitCode());
  }
  return 0;
#else
  fmt::print(
      stderr,
      "error: 'svl cov-merge' requires FC4SC coverage support (built with SVL_ENABLE_FC4SC=OFF)\n");
  return static_cast<int>(svl::ExitCode::kUnsupported);
#endif
}

int HandleCovReportSubcommand(int argc, char** argv) {
  std::string input;
  bool json_out = false;
  for (int i = 2; i < argc; ++i) {
    const std::string_view arg(argv[i]);
    if (arg == "--json") {
      json_out = true;
    } else if (!arg.empty() && arg[0] == '-') {
      fmt::print(stderr, "error: unknown option '{}' for 'svl cov-report'\n", arg);
      return static_cast<int>(svl::ExitCode::kUsage);
    } else {
      input = std::string(arg);
    }
  }
  if (input.empty()) {
    fmt::print(stderr, "usage: svl cov-report <db.xml> [--json]\n");
    return static_cast<int>(svl::ExitCode::kUsage);
  }
#ifdef SVL_HAS_FC4SC
  auto rep = svl::fc4sc_adapter::ReadUcisCoverageReport(input);
  if (!rep.has_value()) {
    fmt::print(stderr, "{}\n", rep.error().Format());
    return static_cast<int>(rep.error().CliExitCode());
  }
  if (json_out) {
    fmt::print("{}\n", svl::fc4sc_adapter::FormatCoverageReportJson(*rep));
  } else {
    fmt::print("{}", svl::fc4sc_adapter::FormatCoverageReportText(*rep));
  }
  return 0;
#else
  (void)json_out;
  fmt::print(stderr,
             "error: 'svl cov-report' requires FC4SC coverage support (built with "
             "SVL_ENABLE_FC4SC=OFF)\n");
  return static_cast<int>(svl::ExitCode::kUnsupported);
#endif
}

}  // namespace

int main(int argc, char** argv) {
  if (argc >= 2) {
    const std::string_view sub(argv[1]);
    if (sub == "mcp") {
      std::optional<std::filesystem::path> bridge_dir;
      bool mcp_sim_only = false;
      if (const char* env = std::getenv("SVL_UI_BRIDGE_DIR"); env != nullptr && env[0] != '\0') {
        bridge_dir = std::filesystem::path(env);
      }
      for (int i = 2; i < argc; ++i) {
        if (std::string_view(argv[i]) == "--ui-bridge-dir" && i + 1 < argc) {
          bridge_dir = std::filesystem::path(argv[++i]);
        } else if (std::string_view(argv[i]) == "--sim-only") {
          mcp_sim_only = true;
        }
      }
      svl::mcp::SessionFactories factories;
      if (!mcp_sim_only) {
#ifdef SVL_HAS_CRAVE
        factories.create_solver = [](uint32_t seed, std::string_view solver_name) {
          svl::crave_adapter::CraveOptions copts;
          copts.seed = seed;
          copts.backend = svl::crave_adapter::ParseCraveBackend(solver_name)
                              .value_or(svl::crave_adapter::CraveBackend::kZ3);
          return svl::crave_adapter::CreateCraveSolver(copts);
        };
#endif
#ifdef SVL_HAS_FC4SC
        factories.create_coverage = []() { return svl::fc4sc_adapter::CreateFc4scCollector(); };
#endif
      }
#ifdef SVL_HAS_LP
      factories.create_power_engine = [](const svl::sim::LpOptions& lp_opts) {
        return svl::lp::CreateLpEngine(lp_opts);
      };
#endif
      svl::mcp::McpServer server(std::move(bridge_dir), std::move(factories));
      return server.RunStdio(std::cin, std::cout);
    }
    if (sub == "cov-merge") {
      return HandleCovMergeSubcommand(argc, argv);
    }
    if (sub == "cov-report") {
      return HandleCovReportSubcommand(argc, argv);
    }
    if (sub == "inspect" || sub == "cone" || sub == "x-origin" || sub == "wave-window" ||
        sub == "diff-traces") {
      return HandleEvidenceSubcommand(sub, argc, argv);
    }
    if (sub == "diagnose") {
      return HandleDiagnoseSubcommand(argc, argv);
    }
    if (sub == "cosim") {
      return HandleCosimSubcommand(argc, argv);
    }
    if (sub == "cocotb") {
      return HandleCocotbSubcommand(argc, argv);
    }
  }

  ParsedInputs in;
  svl::sim::RunOptions run_opts;
  bool json_mode = false;
  bool stats_json = false;
  bool launch_gui = false;
  bool sim_only = false;
  uint32_t crv_seed = 1;
  std::string solver_name = "z3";
  std::optional<std::filesystem::path> cov_out_path;
  std::string backend_name = "scalar";

  for (int i = 1; i < argc; ++i) {
    const std::string_view arg(argv[i]);
    if (arg == "-h" || arg == "--help") {
      PrintHelp();
      return 0;
    }
    if (arg == "-V" || arg == "--version") {
      fmt::print("svl {} (C++23)\n", kSvlVersion);
      return 0;
    }
    if (arg == "-gui" || arg == "--gui") {
      launch_gui = true;
      continue;
    }
    if (arg == "--sim-only") {
      sim_only = true;
      continue;
    }
    if (arg == "--seed" && i + 1 < argc) {
      crv_seed = static_cast<uint32_t>(std::strtoul(argv[++i], nullptr, 10));
      continue;
    }
    if (arg == "--solver" && i + 1 < argc) {
      solver_name = argv[++i];
      if (solver_name != "z3" && solver_name != "cudd" && solver_name != "Z3" &&
          solver_name != "CUDD") {
        fmt::print(stderr, "error: unknown solver '{}' (expected z3 or cudd)\n", solver_name);
        return static_cast<int>(svl::ExitCode::kUsage);
      }
      continue;
    }
    if (arg == "--cov-out" && i + 1 < argc) {
      cov_out_path = argv[++i];
      continue;
    }
    if (arg == "--json") {
      json_mode = true;
      continue;
    }
    if (arg == "--stats-json") {
      stats_json = true;
      continue;
    }
    if (arg == "--strict-time-limit") {
      run_opts.strict_time_limit = true;
      continue;
    }
    if (arg == "--backend" && i + 1 < argc) {
      backend_name = argv[++i];
      if (backend_name == "scalar") {
        run_opts.backend = svl::sim::BackendKind::kCpuScalar;
      } else if (backend_name == "parallel") {
        run_opts.backend = svl::sim::BackendKind::kCpuParallel;
      } else {
        fmt::print(stderr, "error: unknown backend '{}' (expected scalar or parallel)\n",
                   backend_name);
        return static_cast<int>(svl::ExitCode::kUsage);
      }
      continue;
    }
    if (arg == "--threads" && i + 1 < argc) {
      run_opts.threads = static_cast<uint32_t>(std::strtoul(argv[++i], nullptr, 10));
      continue;
    }
    if (arg == "--vcd" && i + 1 < argc) {
      run_opts.vcd_path = argv[++i];
      continue;
    }
    svl::Status st = svl::OkStatus();
    if (TryConsumeCommonOption(argc, argv, i, in, run_opts.max_time, st)) {
      if (!st.has_value()) {
        if (json_mode || stats_json) {
          fmt::print("{}\n", FormatErrorJson(st.error()));
        } else {
          fmt::print(stderr, "{}\n", st.error().Format());
        }
        return static_cast<int>(st.error().CliExitCode());
      }
      continue;
    }
    if (!arg.empty() && arg[0] == '-') {
      fmt::print(stderr, "error: unknown option '{}'\n", arg);
      return static_cast<int>(svl::ExitCode::kUsage);
    }
    in.files.emplace_back(arg);
  }

  if (launch_gui) {
    std::error_code ec;
    const auto self_dir = std::filesystem::canonical(argv[0], ec).parent_path();
    const auto sibling_studio = self_dir.parent_path() / "svl-studio" / "host" / "svl-studio";
    const auto same_dir_studio = self_dir / "svl-studio";
    std::string extra;
    for (const auto& f : in.files) {
      extra += " \"" + f.string() + "\"";
    }
    if (std::filesystem::exists(same_dir_studio, ec)) {
      return std::system(("\"" + same_dir_studio.string() + "\"" + extra).c_str()) == 0 ? 0 : 1;
    }
    if (std::filesystem::exists(sibling_studio, ec)) {
      return std::system(("\"" + sibling_studio.string() + "\"" + extra).c_str()) == 0 ? 0 : 1;
    }
#ifdef __APPLE__
    if (std::filesystem::exists("/Applications/SVL.app", ec)) {
      return std::system("open -a /Applications/SVL.app") == 0 ? 0 : 1;
    }
#endif
    fmt::print(stderr, "error: svl-studio GUI host binary not found\n");
    return static_cast<int>(svl::ExitCode::kUsage);
  }

  if (in.files.empty()) {
    PrintHelp();
    return static_cast<int>(svl::ExitCode::kUsage);
  }

  if (!sim_only) {
#ifdef SVL_HAS_CRAVE
    in.comp_opts.features.enable_crv = true;
#endif
#ifdef SVL_HAS_FC4SC
    in.comp_opts.features.enable_coverage = true;
#endif
  }

  auto design = svl::frontend::CompileFiles(in.files, in.comp_opts);
  if (!design.has_value()) {
    if (json_mode || stats_json) {
      fmt::print("{}\n", FormatErrorJson(design.error()));
    } else {
      fmt::print(stderr, "{}\n", design.error().Format());
    }
    return static_cast<int>(design.error().CliExitCode());
  }

  svl::sim::Kernel kernel(*design, run_opts);

  auto lp_engine_res = MakePowerEngineIfConfigured(in);
  if (!lp_engine_res.has_value()) {
    if (json_mode || stats_json) {
      fmt::print("{}\n", FormatErrorJson(lp_engine_res.error()));
    } else {
      fmt::print(stderr, "{}\n", lp_engine_res.error().Format());
    }
    return static_cast<int>(lp_engine_res.error().CliExitCode());
  }
  std::unique_ptr<svl::sim::PowerIntentEngine> lp_engine = std::move(*lp_engine_res);
  if (lp_engine != nullptr) {
    kernel.SetPowerIntentEngine(lp_engine.get());
  }

  std::unique_ptr<svl::sim::ConstraintSolver> crv_solver;
  std::unique_ptr<svl::sim::CoverageCollector> cov_collector;
  if (!sim_only) {
#ifdef SVL_HAS_CRAVE
    svl::crave_adapter::CraveOptions copts;
    copts.seed = crv_seed;
    copts.backend = svl::crave_adapter::ParseCraveBackend(solver_name)
                        .value_or(svl::crave_adapter::CraveBackend::kZ3);
    crv_solver = svl::crave_adapter::CreateCraveSolver(copts);
    if (crv_solver != nullptr) {
      kernel.SetConstraintSolver(crv_solver.get());
    }
#else
    (void)crv_seed;
#endif
#ifdef SVL_HAS_FC4SC
    cov_collector = svl::fc4sc_adapter::CreateFc4scCollector();
    if (cov_collector != nullptr) {
      kernel.SetCoverageCollector(cov_collector.get());
    }
#endif
  }

  svl::dpi::DpiRuntime dpi;
  if (!in.sv_libs.empty()) {
    for (const auto& lib : in.sv_libs) {
      if (auto st = dpi.LoadLibrary(lib); !st.has_value()) {
        if (json_mode || stats_json) {
          fmt::print("{}\n", FormatErrorJson(st.error()));
        } else {
          fmt::print(stderr, "{}\n", st.error().Format());
        }
        return static_cast<int>(st.error().CliExitCode());
      }
    }
    dpi.Attach(*design, kernel);
  }

  svl::Result<svl::sim::RunResult> res = svl::sim::RunResult{};
  std::string vpi_log;
  if (!in.vpi_libs.empty()) {
    svl::vpi::VpiSession vpi(*design, kernel);
    for (const auto& vlib : in.vpi_libs) {
      if (auto st = vpi.LoadPlugin(vlib); !st.has_value()) {
        if (json_mode || stats_json) {
          fmt::print("{}\n", FormatErrorJson(st.error()));
        } else {
          fmt::print(stderr, "{}\n", st.error().Format());
        }
        return static_cast<int>(st.error().CliExitCode());
      }
    }
    res = vpi.Run();
    vpi_log = vpi.VpiLog();
  } else {
    res = kernel.Run();
  }

  if (!res.has_value()) {
    if (json_mode || stats_json) {
      fmt::print("{}\n", FormatErrorJson(res.error()));
    } else {
      fmt::print(stderr, "{}\n", res.error().Format());
    }
    return static_cast<int>(res.error().CliExitCode());
  }

  if (cov_out_path.has_value()) {
    if (cov_collector == nullptr) {
      fmt::print(
          stderr,
          "error: --cov-out requires FC4SC coverage support (disabled in --sim-only mode)\n");
      return static_cast<int>(svl::ExitCode::kUnsupported);
    }
    if (auto st = cov_collector->SaveUcis(cov_out_path->string()); !st.has_value()) {
      fmt::print(stderr, "{}\n", st.error().Format());
      return static_cast<int>(st.error().CliExitCode());
    }
  }

  if (stats_json) {
    fmt::print("{}\n", FormatStatsJson(*design, *res, backend_name));
  } else if (json_mode) {
    fmt::print("{}\n", FormatRunJson(*res, backend_name));
  } else {
    fmt::print("{}", res->stdout_text);
    if (!vpi_log.empty()) {
      fmt::print("{}", vpi_log);
    }
  }
  return static_cast<int>(svl::ExitCode::kOk);
}
