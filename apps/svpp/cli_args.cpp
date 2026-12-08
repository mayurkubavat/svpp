#include <fmt/format.h>
#include <yyjson.h>

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <fstream>
#include <sstream>

#include "cli_internal.hpp"
#include "svpp/dpi/dpi.hpp"
#ifdef SVPP_HAS_LP
#include "svpp/lp/lp_engine.hpp"
#endif

namespace svpp::cli {

void PrintBriefUsage() {
  fmt::print(
      "sv++ {} — IEEE 1800-2023 SystemVerilog, IEEE 1666 SystemC & IEEE 1801 UPF simulator\n"
      "\n"
      "Usage:\n"
      "  sv++ [options] <file.sv>...   Compile and simulate design files\n"
      "  sv++ -gui [file.sv]           Launch the SV++ desktop workbench\n"
      "  sv++ <command> [options]      Run check, inspect, cone, x-origin, cosim, mcp\n"
      "\n"
      "Run 'sv++ --help' for all options and subcommands.\n",
      kSvppVersion);
}

void PrintHelp() {
  fmt::print(
      "sv++ {} (C++23 IEEE 1800-2023 SystemVerilog & IEEE 1666 SystemC simulator)\n"
      "\n"
      "Usage:\n"
      "  sv++ [options] <file.sv>...\n"
      "  sv++ check       [options] <file.sv>...\n"
      "  sv++ inspect     [options] <file.sv|trace.vcd>\n"
      "  sv++ cone        [options] <file.sv> --signal <path>\n"
      "  sv++ x-origin    [options] <file.sv> --signal <path>\n"
      "  sv++ wave-window [options] <file.sv|trace.vcd>\n"
      "  sv++ diff-traces [options] <lhs.vcd|lhs.sv> <rhs.vcd|rhs.sv>\n"
      "  sv++ diagnose    [options] <file.sv>\n"
      "  sv++ cosim       [options] <dut.sv> [--ref <ref.sv|ref.vcd>]\n"
      "  sv++ cocotb      [options] <file.sv>... --module <py_mod>\n"
      "  sv++ batch       [options] (<file.sv>... --run <spec>... | --suite <name>=<file.sv>...)\n"
      "  sv++ cov-merge   <in1.xml> [in2.xml ...] -o <out.xml>\n"
      "  sv++ cov-report  <db.xml> [--json]\n"
      "  sv++ mcp         [--ui-bridge-dir <dir>] [--sim-only]\n"
      "  sv++ studio      [--port <N>] <status|open|add-signals|cursor|zoom|sim|reload|loads|wcp>\n"
      "  sv++ -gui        [file.sv]\n"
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
      "{}"
      "  --vcd <path>            Write IEEE 1364 VCD waveform to <path>\n"
      "  --fst <path>            Write compressed FST waveform (zlib) to <path>\n"
      "  --fst-depth <N>         Selective $dumpvars depth for --fst (0 = all)\n"
      "  --fst-scope <scope>     Selective $dumpvars scope prefix for --fst\n"
      "  -i, --interactive       Launch interactive simulation console\n"
      "  --save <ckpt>           Save deterministic simulation checkpoint at pause/end\n"
      "  --restart <ckpt>        Restore simulation state from checkpoint before running\n"
      "  -timescale <u/p>        Override default simulation timescale (e.g. 1ns/1ps)\n"
      "  +<ARG>[=<VAL>]          Forward runtime plusarg to $test$plusargs/$value$plusargs\n"
      "  --diag-format=FMT       Diagnostic format: human|json|sarif (default: human)\n"
      "  -Werror                 Promote all compiler warnings to errors\n"
      "  -Wno-<id>               Suppress warning by code or slug (e.g. -Wno-W1501)\n"
      "  --json                  Emit structured JSON result (`svpp.run/1`)\n"
      "  --stats-json            Emit structured design/run stats (`svpp.stats/1`)\n"
      "  --junit <path>          Write JUnit XML test report to <path>\n"
      "  -gui, --gui             Launch the SV++ desktop workbench\n"
      "  -V, --version           Print version and exit\n"
      "  -h, --help              Print this help and exit\n",
      kSvppVersion, RuntimeLimitHelpText());
}

std::string WriteMut(yyjson_mut_doc* doc) {
  size_t len = 0;
  char* raw = yyjson_mut_write(doc, YYJSON_WRITE_NOFLAG, &len);
  std::string out(raw != nullptr ? raw : "{}", raw != nullptr ? len : 2);
  std::free(raw);
  yyjson_mut_doc_free(doc);
  return out;
}

std::string FormatRunJson(const svpp::sim::RunResult& res, std::string_view backend_name) {
  yyjson_mut_doc* doc = yyjson_mut_doc_new(nullptr);
  yyjson_mut_val* root = yyjson_mut_obj(doc);
  yyjson_mut_doc_set_root(doc, root);

  yyjson_mut_obj_add_str(doc, root, "schema", "svpp.run/1");
  yyjson_mut_obj_add_str(doc, root, "status", "ok");
  yyjson_mut_obj_add_strncpy(doc, root, "backend", backend_name.data(), backend_name.size());
  yyjson_mut_obj_add_uint(doc, root, "end_time", res.end_time);
  yyjson_mut_obj_add_uint(doc, root, "delta_count", res.delta_count);
  yyjson_mut_obj_add_uint(doc, root, "wall_us", res.wall_us);
  yyjson_mut_obj_add_bool(doc, root, "finished", res.finished_by_system_task);
  yyjson_mut_obj_add_bool(doc, root, "hit_time_limit", res.hit_time_limit);
  yyjson_mut_obj_add_bool(doc, root, "interrupted", res.stopped_externally);
  yyjson_mut_obj_add_strncpy(doc, root, "stdout", res.stdout_text.data(), res.stdout_text.size());
  return WriteMut(doc);
}

std::string FormatStatsJson(const svpp::ir::SimDesign& design, const svpp::sim::RunResult& res,
                            std::string_view backend_name) {
  yyjson_mut_doc* doc = yyjson_mut_doc_new(nullptr);
  yyjson_mut_val* root = yyjson_mut_obj(doc);
  yyjson_mut_doc_set_root(doc, root);

  yyjson_mut_obj_add_str(doc, root, "schema", "svpp.stats/1");
  yyjson_mut_obj_add_strncpy(doc, root, "version", kSvppVersion.data(), kSvppVersion.size());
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
  yyjson_mut_obj_add_bool(doc, root, "interrupted", res.stopped_externally);
  return WriteMut(doc);
}

std::string FormatErrorJson(const svpp::Error& err) {
  yyjson_mut_doc* doc = yyjson_mut_doc_new(nullptr);
  yyjson_mut_val* root = yyjson_mut_obj(doc);
  yyjson_mut_doc_set_root(doc, root);

  yyjson_mut_obj_add_str(doc, root, "schema", "svpp.error/1");
  const std::string_view code = svpp::ErrorCodeName(err.code);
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

namespace {

svpp::Result<int32_t> ParseSingleTimescaleUnit(std::string_view raw) {
  while (!raw.empty() && std::isspace(static_cast<unsigned char>(raw.front())) != 0) {
    raw.remove_prefix(1);
  }
  while (!raw.empty() && std::isspace(static_cast<unsigned char>(raw.back())) != 0) {
    raw.remove_suffix(1);
  }
  size_t split = 0;
  while (split < raw.size() && std::isdigit(static_cast<unsigned char>(raw[split])) != 0) {
    ++split;
  }
  const std::string_view mag = raw.substr(0, split);
  const std::string_view unit = raw.substr(split);
  int32_t mag_exp = 0;
  if (mag == "1") {
    mag_exp = 0;
  } else if (mag == "10") {
    mag_exp = 1;
  } else if (mag == "100") {
    mag_exp = 2;
  } else {
    return std::unexpected(svpp::Error::Make(
        svpp::ErrorCode::kInvalidOption,
        fmt::format("invalid timescale magnitude '{}' (expected 1, 10, or 100)", mag)));
  }
  int32_t unit_exp = 0;
  if (unit == "s") {
    unit_exp = 0;
  } else if (unit == "ms") {
    unit_exp = -3;
  } else if (unit == "us") {
    unit_exp = -6;
  } else if (unit == "ns") {
    unit_exp = -9;
  } else if (unit == "ps") {
    unit_exp = -12;
  } else if (unit == "fs") {
    unit_exp = -15;
  } else {
    return std::unexpected(svpp::Error::Make(
        svpp::ErrorCode::kInvalidOption,
        fmt::format("invalid timescale unit '{}' (expected s|ms|us|ns|ps|fs)", unit)));
  }
  return unit_exp + mag_exp;
}

}  // namespace

svpp::Result<svpp::ir::TimescaleInfo> ParseTimescaleFlag(std::string_view spec) {
  const size_t slash = spec.find('/');
  if (slash == std::string_view::npos) {
    return std::unexpected(svpp::Error::Make(
        svpp::ErrorCode::kInvalidOption,
        fmt::format("invalid -timescale '{}' (expected <unit>/<precision>, e.g. 1ns/1ps)", spec)));
  }
  SVPP_ASSIGN_OR_RETURN(const int32_t u_exp, ParseSingleTimescaleUnit(spec.substr(0, slash)));
  SVPP_ASSIGN_OR_RETURN(const int32_t p_exp, ParseSingleTimescaleUnit(spec.substr(slash + 1u)));
  if (p_exp > u_exp) {
    return std::unexpected(svpp::Error::Make(
        svpp::ErrorCode::kInvalidOption,
        fmt::format("invalid -timescale '{}': precision must not be coarser than unit", spec)));
  }
  return svpp::ir::TimescaleInfo{.unit_exp = u_exp, .precision_exp = p_exp};
}

svpp::Result<std::unique_ptr<svpp::sim::PowerIntentEngine>> MakePowerEngineIfConfigured(
    const ParsedInputs& in) {
  if (!in.upf_path.has_value()) {
    return std::unique_ptr<svpp::sim::PowerIntentEngine>{};
  }
#ifdef SVPP_HAS_LP
  const auto lint_mode = svpp::lp::ParseLpLintMode(in.lp_lint_str);
  if (!lint_mode.has_value()) {
    return std::unexpected(svpp::Error::Make(
        svpp::ErrorCode::kInvalidOption,
        fmt::format("invalid --lp-lint '{}' (expected off|warn|error)", in.lp_lint_str)));
  }
  const auto corrupt_pol = svpp::lp::ParseLpCorruptPolicy(in.lp_corrupt_str);
  if (!corrupt_pol.has_value()) {
    return std::unexpected(svpp::Error::Make(
        svpp::ErrorCode::kInvalidOption,
        fmt::format("invalid --lp-corrupt '{}' (expected x|flip|scramble|jitter|zero|one)",
                    in.lp_corrupt_str)));
  }
  svpp::sim::LpOptions opts;
  opts.upf_path = *in.upf_path;
  opts.lint_mode = *lint_mode;
  opts.corrupt_policy = *corrupt_pol;
  opts.seed = in.lp_seed;
  if (in.lp_ucis_path.has_value()) {
    opts.ucis_out = *in.lp_ucis_path;
  }
  return svpp::lp::CreateLpEngine(std::move(opts));
#else
  return std::unexpected(
      svpp::Error::Make(svpp::ErrorCode::kUnsupportedConstruct,
                        "--upf requires UPF low-power support (built with SVPP_ENABLE_LP=OFF)"));
#endif
}

svpp::Status ParseFilelist(const std::filesystem::path& fl_path, bool relative_to_filelist,
                           ParsedInputs& out, uint32_t depth) {
  if (depth > 16u) {
    return std::unexpected(
        svpp::Error::Make(svpp::ErrorCode::kInvalidOption, "nested filelist depth limit exceeded"));
  }
  std::ifstream in(fl_path);
  if (!in.is_open()) {
    return std::unexpected(svpp::Error::Make(
        svpp::ErrorCode::kIo, fmt::format("failed to open filelist '{}'", fl_path.string())));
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
      while (i + 1 < n && (content[i] != '*' || content[i + 1] != '/')) {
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
    auto need_val = [&](std::string_view opt) -> svpp::Status {
      if (t + 1 >= tokens.size()) {
        return std::unexpected(svpp::Error::Make(
            svpp::ErrorCode::kInvalidOption,
            fmt::format("missing argument for '{}' in filelist '{}'", opt, fl_path.string())));
      }
      return svpp::OkStatus();
    };
    if (arg == "-f") {
      SVPP_RETURN_IF_ERROR(need_val(arg));
      SVPP_RETURN_IF_ERROR(ParseFilelist(resolve_path(tokens[++t]), false, out, depth + 1));
    } else if (arg == "-F") {
      SVPP_RETURN_IF_ERROR(need_val(arg));
      SVPP_RETURN_IF_ERROR(ParseFilelist(resolve_path(tokens[++t]), true, out, depth + 1));
    } else if (arg == "-I") {
      SVPP_RETURN_IF_ERROR(need_val(arg));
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
    } else if (arg == "-D") {
      SVPP_RETURN_IF_ERROR(need_val(arg));
      ParseKeyValue(tokens[++t], out.comp_opts.defines);
    } else if (arg.starts_with("-D") && arg.size() > 2) {
      ParseKeyValue(arg.substr(2), out.comp_opts.defines);
    } else if (arg.starts_with("+define+")) {
      ParseKeyValue(arg.substr(8), out.comp_opts.defines);
    } else if (arg == "-G") {
      SVPP_RETURN_IF_ERROR(need_val(arg));
      ParseKeyValue(tokens[++t], out.comp_opts.param_overrides);
    } else if (arg == "--top") {
      SVPP_RETURN_IF_ERROR(need_val(arg));
      out.comp_opts.top_module = tokens[++t];
    } else if (arg == "-sv_lib") {
      SVPP_RETURN_IF_ERROR(need_val(arg));
      out.sv_libs.push_back(resolve_path(tokens[++t]));
    } else if (arg == "--vpi") {
      SVPP_RETURN_IF_ERROR(need_val(arg));
      out.vpi_libs.push_back(resolve_path(tokens[++t]));
    } else if (arg == "-Werror") {
      out.comp_opts.diag_filter.warnings_as_errors = true;
    } else if (arg.starts_with("-Wno-") && arg.size() > 5) {
      out.comp_opts.diag_filter.AddSuppress(std::string(arg.substr(5)));
    } else if (arg == "-timescale" || arg == "--timescale") {
      SVPP_RETURN_IF_ERROR(need_val(arg));
      SVPP_ASSIGN_OR_RETURN(out.timescale_override, ParseTimescaleFlag(tokens[++t]));
      out.comp_opts.timescale_override = out.timescale_override;
    } else if (arg.starts_with("+") && arg.size() > 1) {
      out.plusargs.emplace_back(arg.substr(1));
    } else if (!arg.empty() && arg[0] == '-') {
      return std::unexpected(svpp::Error::Make(
          svpp::ErrorCode::kInvalidOption,
          fmt::format("unknown option '{}' in filelist '{}'", arg, fl_path.string())));
    } else if (!arg.empty()) {
      out.files.push_back(resolve_path(arg));
    }
  }
  return svpp::OkStatus();
}

svpp::Result<RecordedSim> CompileAndRecord(const ParsedInputs& in,
                                           std::optional<uint64_t> max_time) {
  SVPP_ASSIGN_OR_RETURN(svpp::ir::SimDesign design,
                        svpp::frontend::CompileFiles(in.files, in.comp_opts));
  if (in.timescale_override.has_value()) {
    design.timescale = *in.timescale_override;
  }
  ScopedSignalStopGuard sig_guard;
  svpp::sim::RunOptions ropts;
  ropts.max_time = max_time;
  ropts.plusargs = in.plusargs;
  ApplyRuntimeLimits(in.limits, ropts);
  ropts.stop_flag = sig_guard.StopFlag();

  RecordedSim out;
  out.design = std::move(design);
  ApplyWaveDbLimit(in.limits, out.wavedb);
  svpp::wavedb::WaveDbRecorder rec(out.wavedb, out.design);
  svpp::sim::Kernel kernel(out.design, ropts);

  SVPP_ASSIGN_OR_RETURN(std::unique_ptr<svpp::sim::PowerIntentEngine> lp_engine,
                        MakePowerEngineIfConfigured(in));
  if (lp_engine != nullptr) {
    kernel.SetPowerIntentEngine(lp_engine.get());
  }

  svpp::dpi::DpiRuntime dpi;
  if (!in.sv_libs.empty()) {
    for (const auto& lib : in.sv_libs) {
      SVPP_RETURN_IF_ERROR(dpi.LoadLibrary(lib));
    }
    dpi.Attach(out.design, kernel);
  }

  rec.CaptureInitial(kernel.State());
  kernel.SetPhaseHook(&rec);
  SVPP_ASSIGN_OR_RETURN(out.run_result, kernel.Run());
  return out;
}

svpp::Result<svpp::wavedb::WaveDb> LoadWaveDbFromPath(const std::filesystem::path& p,
                                                      const svpp::frontend::CompileOptions& copts,
                                                      std::optional<uint64_t> max_time,
                                                      const RuntimeLimitOptions& limits) {
  if (p.extension() == ".vcd" || p.extension() == ".fst") {
    return svpp::wavedb::WaveDb::LoadAuto(p, WaveDbCapBytes(limits));
  }
  ParsedInputs pi;
  pi.comp_opts = copts;
  pi.limits = limits;
  pi.files.push_back(p);
  SVPP_ASSIGN_OR_RETURN(RecordedSim rec, CompileAndRecord(pi, max_time));
  return std::move(rec.wavedb);
}

bool TryConsumeCommonOption(int argc, char** argv, int& i, ParsedInputs& in,
                            std::optional<uint64_t>& max_time, svpp::Status& err_out) {
  if (TryConsumeDiagOption(argc, argv, i, in, err_out)) {
    return true;
  }
  const std::string_view arg(argv[i]);
  auto require_arg = [&](std::string_view opt) -> bool {
    if (i + 1 >= argc) {
      err_out = std::unexpected(svpp::Error::Make(
          svpp::ErrorCode::kInvalidOption, fmt::format("missing argument for option '{}'", opt)));
      return false;
    }
    return true;
  };
  if (arg == "--top") {
    if (require_arg(arg)) {
      in.comp_opts.top_module = argv[++i];
    }
    return true;
  }
  if (arg == "-f") {
    if (require_arg(arg)) {
      err_out = ParseFilelist(argv[++i], false, in);
    }
    return true;
  }
  if (arg == "-F") {
    if (require_arg(arg)) {
      err_out = ParseFilelist(argv[++i], true, in);
    }
    return true;
  }
  if (arg == "-I") {
    if (require_arg(arg)) {
      in.comp_opts.include_dirs.emplace_back(argv[++i]);
    }
    return true;
  }
  if (arg.starts_with("+incdir+")) {
    in.comp_opts.include_dirs.emplace_back(arg.substr(8));
    return true;
  }
  if (arg == "-D") {
    if (require_arg(arg)) {
      ParseKeyValue(argv[++i], in.comp_opts.defines);
    }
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
  if (arg == "-G") {
    if (require_arg(arg)) {
      ParseKeyValue(argv[++i], in.comp_opts.param_overrides);
    }
    return true;
  }
  if (arg == "-sv_lib") {
    if (require_arg(arg)) {
      in.sv_libs.emplace_back(argv[++i]);
    }
    return true;
  }
  if (arg == "--vpi") {
    if (require_arg(arg)) {
      in.vpi_libs.emplace_back(argv[++i]);
    }
    return true;
  }
  if (arg == "--max-time") {
    if (require_arg(arg)) {
      max_time = std::strtoull(argv[++i], nullptr, 10);
    }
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
  if (arg == "-timescale" || arg == "--timescale") {
    if (require_arg(arg)) {
      auto ts = ParseTimescaleFlag(argv[++i]);
      if (!ts.has_value()) {
        err_out = std::unexpected(ts.error());
      } else {
        in.timescale_override = *ts;
        in.comp_opts.timescale_override = *ts;
      }
    }
    return true;
  }
  if (arg.starts_with("-timescale=") || arg.starts_with("--timescale=")) {
    const size_t eq = arg.find('=');
    auto ts = ParseTimescaleFlag(arg.substr(eq + 1u));
    if (!ts.has_value()) {
      err_out = std::unexpected(ts.error());
    } else {
      in.timescale_override = *ts;
      in.comp_opts.timescale_override = *ts;
    }
    return true;
  }
  if (arg.starts_with("+") && arg.size() > 1) {
    in.plusargs.emplace_back(arg.substr(1));
    return true;
  }
  if (TryConsumeRuntimeLimitOption(argc, argv, i, in.limits, err_out)) {
    return true;
  }
  return false;
}

}  // namespace svpp::cli
