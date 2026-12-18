#include <fmt/format.h>
#include <yyjson.h>

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cstdlib>
#include <fstream>
#include <limits>
#include <sstream>

#include "cli_internal.hpp"
#include "sv/query/filelist.hpp"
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
      "  sv++ analyze     [-work <lib>] [--lib-dir <dir>] [options] <file.sv>...\n"
      "  sv++ elaborate   -top <top> [-L <lib>...] [--lib-dir <dir>] [--cache-dir <dir>] -o "
      "<snap>\n"
      "  sv++ simulate    <snapshot> [options]\n"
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
      "  --top <module|config>   Select explicit top module or configuration\n"
      "  --config <name>         Select IEEE 1800-2023 Clause 33 configuration\n"
      "  -libmap <file>          Load IEEE 1800-2023 Clause 33 library map file\n"
      "  -L <lib>                Append library to default search order\n"
      "  -v <file>               Add on-demand library cell file\n"
      "  -y <dir>                Add on-demand library cell search directory\n"
      "  +libext+<ext>[+<ext>]   File extensions searched under -y directories\n"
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
      "  --xprop off|tmerge|xmerge  X-propagation pessimism mode (default: off)\n"
      "  --xprop-scope <glob>    Enable X-prop only on matching instance hierarchy paths\n"
      "  --xprop-module <name>   Enable X-prop only on matching module names\n"
      "  --xprop-exclude <glob>  Exclude matching scopes or modules from X-prop\n"
      "  --xprop-clock on|off    X-prop on ambiguous clock/reset edges (default: on)\n"
      "  --xprop-warn-2state     Warn & count 4-state X/Z -> 2-state truncation\n"
      "  --backend scalar|parallel  Execution backend (default: scalar)\n"
      "  --threads <N>           Worker threads for parallel backend (default: 4)\n"
      "  --max-time <T>          Stop simulation at time T\n"
      "  --strict-time-limit     Exit with code 5 if --max-time is reached\n"
      "{}"
      "  --max-macro-expansions <N>  Preprocessor macro expansion budget (default: 2000000, "
      "0=off)\n"
      "  --max-expanded-mb <MB>  Preprocessor expanded byte budget in MiB (default: 256, 0=off)\n"
      "  -vcs-compat             Enable legacy =?= / !?= case-equality operators\n"
      "  --vcd <path>            Write IEEE 1364 VCD waveform to <path>\n"
      "  --fst <path>            Write compressed FST waveform (zlib) to <path>\n"
      "  --fst-depth <N>         Selective $dumpvars depth for --fst (0 = all)\n"
      "  --fst-scope <scope>     Selective $dumpvars scope prefix for --fst\n"
      "  -i, --interactive       Launch interactive simulation console\n"
      "  --save <ckpt>           Save deterministic simulation checkpoint at pause/end\n"
      "  --restart <ckpt>        Restore simulation state from checkpoint before running\n"
      "  -timescale <u/p>        Override default simulation timescale (e.g. 1ns/1ps)\n"
      "  -mfcu                   Multi-file single compilation unit (default, IEEE §3.12.1)\n"
      "  -sfcu                   Single-file isolated compilation units (IEEE §3.12.1)\n"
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
  yyjson_write_err err{};
  char* raw = yyjson_mut_write_opts(doc, YYJSON_WRITE_NOFLAG, nullptr, &len, &err);
  if (raw == nullptr && err.code == YYJSON_WRITE_ERROR_INVALID_STRING) {
    // Packed %s can emit arbitrary bytes. Together these flags replace malformed
    // UTF-8 with U+FFFD and keep the rest of the report, including its verdict.
    raw = yyjson_mut_write(doc, YYJSON_WRITE_ALLOW_INVALID_UNICODE | YYJSON_WRITE_ESCAPE_UNICODE,
                           &len);
  }
  std::string out(raw != nullptr ? raw : "{}", raw != nullptr ? len : 2);
  std::free(raw);
  yyjson_mut_doc_free(doc);
  return out;
}

namespace {

void AddRunOutcome(yyjson_mut_doc* doc, yyjson_mut_val* root, const svpp::sim::RunResult& res,
                   const RunOutcome& outcome) {
  const auto reason = svpp::sim::StopReasonName(res.stop_event.reason);
  yyjson_mut_obj_add_str(doc, root, "verdict", VerdictName(outcome.verdict));
  yyjson_mut_obj_add_strncpy(doc, root, "stop_reason", reason.data(), reason.size());
  yyjson_mut_obj_add_uint(doc, root, "assertions_passed", res.assertions_passed);
  yyjson_mut_obj_add_uint(doc, root, "assertions_failed", res.assertions_failed);
  yyjson_mut_obj_add_uint(doc, root, "fatal_count", res.fatal_count);
  yyjson_mut_obj_add_uint(doc, root, "error_count", res.error_count);
  yyjson_mut_obj_add_bool(doc, root, "uvm_report_errors", outcome.uvm_report_errors);
  if (outcome.first_failure) {
    const auto& ev = *outcome.first_failure;
    auto* first = yyjson_mut_obj_add_obj(doc, root, "first_assertion_failure");
    yyjson_mut_obj_add_uint(doc, first, "time", ev.time);
    yyjson_mut_obj_add_strncpy(doc, first, "label", ev.label.data(), ev.label.size());
    yyjson_mut_obj_add_strncpy(doc, first, "message", ev.message.data(), ev.message.size());
    if (!outcome.failure_file.empty()) {
      yyjson_mut_obj_add_strcpy(doc, first, "file", outcome.failure_file.c_str());
      yyjson_mut_obj_add_uint(doc, first, "line", outcome.failure_line);
    }
  }
  yyjson_mut_obj_add_uint(doc, root, "end_time", res.end_time);
  yyjson_mut_obj_add_uint(doc, root, "delta_count", res.delta_count);
  yyjson_mut_obj_add_uint(doc, root, "wall_us", res.wall_us);
  yyjson_mut_obj_add_bool(doc, root, "finished", res.finished_by_system_task);
  yyjson_mut_obj_add_bool(doc, root, "hit_time_limit", res.hit_time_limit);
  yyjson_mut_obj_add_bool(doc, root, "interrupted", res.stopped_externally);
}

void AddError(yyjson_mut_doc* doc, yyjson_mut_val* root, const svpp::Error& err) {
  yyjson_mut_obj_add_str(doc, root, "schema", "svpp.error/1");
  const std::string_view code = svpp::ErrorCodeName(err.code);
  yyjson_mut_obj_add_strncpy(doc, root, "code", code.data(), code.size());
  yyjson_mut_obj_add_strncpy(doc, root, "message", err.message.data(), err.message.size());
}

}  // namespace

std::string FormatRunJson(const svpp::sim::RunResult& res, std::string_view backend_name,
                          const RunOutcome& outcome, const svpp::Error* strict_error) {
  yyjson_mut_doc* doc = yyjson_mut_doc_new(nullptr);
  yyjson_mut_val* root = yyjson_mut_obj(doc);
  yyjson_mut_doc_set_root(doc, root);

  if (strict_error != nullptr) {
    AddError(doc, root, *strict_error);
  } else {
    yyjson_mut_obj_add_str(doc, root, "schema", "svpp.run/1");
    // Frozen v1 "status" denotes successful execution of the command. See verdict for the test.
    yyjson_mut_obj_add_str(doc, root, "status", "ok");
  }
  AddRunOutcome(doc, root, res, outcome);
  yyjson_mut_obj_add_strncpy(doc, root, "backend", backend_name.data(), backend_name.size());
  yyjson_mut_obj_add_strncpy(doc, root, "stdout", res.stdout_text.data(), res.stdout_text.size());
  return WriteMut(doc);
}

std::string FormatStatsJson(const svpp::ir::SimDesign& design, const svpp::sim::RunResult& res,
                            std::string_view backend_name, const RunOutcome& outcome) {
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
  yyjson_mut_obj_add_uint(doc, root, "assertions_vacuous", res.assertions_vacuous);
  yyjson_mut_obj_add_uint(doc, root, "assertions_covered", res.assertions_covered);
  yyjson_mut_obj_add_uint(doc, root, "illegal_bin_hits", res.illegal_bin_hits.size());
  yyjson_mut_obj_add_uint(doc, root, "power_events", res.power_events.size());
  yyjson_mut_obj_add_uint(doc, root, "pst_transitions", res.pst_transitions.size());
  yyjson_mut_obj_add_uint(doc, root, "xprop_merges", res.xprop_merges);
  yyjson_mut_obj_add_uint(doc, root, "xprop_2state_losses", res.xprop_2state_losses);
  AddRunOutcome(doc, root, res, outcome);
  return WriteMut(doc);
}

std::string FormatErrorJson(const svpp::Error& err) {
  yyjson_mut_doc* doc = yyjson_mut_doc_new(nullptr);
  yyjson_mut_val* root = yyjson_mut_obj(doc);
  yyjson_mut_doc_set_root(doc, root);

  AddError(doc, root, err);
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

svpp::Result<uint64_t> ParseBudgetU64(std::string_view flag, std::string_view raw) {
  if (raw.empty()) {
    return std::unexpected(svpp::Error::Make(svpp::ErrorCode::kInvalidOption,
                                             fmt::format("missing value for '{}'", flag)));
  }
  uint64_t val = 0;
  const char* begin = raw.data();
  const char* end = raw.data() + raw.size();
  const auto [ptr, ec] = std::from_chars(begin, end, val, 10);
  if (ec != std::errc{} || ptr != end) {
    return std::unexpected(
        svpp::Error::Make(svpp::ErrorCode::kInvalidOption,
                          fmt::format("invalid unsigned integer '{}' for '{}'", raw, flag)));
  }
  return val;
}

bool MatchBudgetFlag(int argc, char** argv, int& i, std::string_view f1, std::string_view f2,
                     std::string_view& val_out, svpp::Status& err_out) {
  const std::string_view arg(argv[i]);
  for (const std::string_view flag : {f1, f2}) {
    if (arg == flag) {
      if (i + 1 >= argc) {
        err_out = std::unexpected(
            svpp::Error::Make(svpp::ErrorCode::kInvalidOption,
                              fmt::format("missing argument for option '{}'", flag)));
        return true;
      }
      val_out = argv[++i];
      return true;
    }
    if (arg.size() > flag.size() && arg.starts_with(flag) && arg[flag.size()] == '=') {
      val_out = arg.substr(flag.size() + 1u);
      return true;
    }
  }
  return false;
}

void SplitPlusList(std::string_view rest, auto&& fn) {
  size_t pos = 0;
  while (pos <= rest.size()) {
    const size_t plus = rest.find('+', pos);
    const std::string_view part =
        (plus == std::string_view::npos) ? rest.substr(pos) : rest.substr(pos, plus - pos);
    if (!part.empty()) {
      fn(part);
    }
    if (plus == std::string_view::npos) {
      break;
    }
    pos = plus + 1u;
  }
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
  sv::query::FilelistParseOptions fl_opts;
  fl_opts.base_dir =
      out.cli_cwd.has_value() ? out.cli_cwd->string() : std::filesystem::current_path().string();
  fl_opts.max_depth = 16u;

  SVPP_ASSIGN_OR_RETURN(
      const sv::query::FilelistResult fl_res,
      sv::query::ParseFilelistFile(fl_path.string(), relative_to_filelist, std::move(fl_opts)));

  for (const svpp::Diagnostic& diag : fl_res.diagnostics) {
    if (diag.severity == svpp::DiagnosticSeverity::kError) {
      return std::unexpected(
          svpp::Error::Make(svpp::DiagnosticCodeToErrorCode(diag.code), diag.message));
    }
    constexpr std::string_view kUnrecPrefix = "unrecognized filelist option '";
    if (diag.severity == svpp::DiagnosticSeverity::kWarning &&
        diag.message.starts_with(kUnrecPrefix)) {
      const size_t q1 = kUnrecPrefix.size();
      const size_t q2 = diag.message.rfind('\'');
      if (q2 != std::string::npos && q2 > q1) {
        const std::string_view tok = std::string_view(diag.message).substr(q1, q2 - q1);
        if (tok.starts_with('+') && tok.size() > 1u) {
          out.plusargs.emplace_back(tok.substr(1u));
        } else if (tok == "-Werror") {
          out.comp_opts.diag_filter.warnings_as_errors = true;
        } else if (tok.starts_with("-Wno-") && tok.size() > 5u) {
          out.comp_opts.diag_filter.AddSuppress(std::string(tok.substr(5u)));
        } else if (tok == "-vcs-compat" || tok == "--vcs-compat") {
          out.comp_opts.vcs_compat_ops = true;
        } else if (tok == "-mfcu" || tok == "--mfcu") {
          out.comp_opts.cu_mode = svpp::frontend::CompilationUnitMode::kMfcu;
        } else if (tok == "-sfcu" || tok == "--sfcu") {
          out.comp_opts.cu_mode = svpp::frontend::CompilationUnitMode::kSfcu;
        } else if (tok.starts_with('-')) {
          return std::unexpected(svpp::Error::Make(
              svpp::ErrorCode::kInvalidOption,
              fmt::format("unknown option '{}' in filelist '{}'", tok, fl_path.string())));
        }
      }
    }
  }

  for (const std::string& inc : fl_res.include_dirs) {
    out.comp_opts.include_dirs.emplace_back(inc);
  }
  for (const auto& [k, v] : fl_res.defines) {
    out.comp_opts.defines.insert_or_assign(k, v);
  }
  for (const auto& [k, v] : fl_res.param_overrides) {
    out.comp_opts.param_overrides.insert_or_assign(k, v);
  }
  if (!fl_res.top_modules.empty()) {
    out.comp_opts.top_module = fl_res.top_modules.back();
  }
  if (fl_res.timescale.has_value()) {
    SVPP_ASSIGN_OR_RETURN(out.timescale_override, ParseTimescaleFlag(*fl_res.timescale));
    out.comp_opts.timescale_override = out.timescale_override;
  }
  if (fl_res.enable_uvm) {
    out.enable_uvm = true;
  }
  for (const std::string& libf : fl_res.lib_files) {
    out.comp_opts.lib_files.emplace_back(libf);
  }
  for (const std::string& libd : fl_res.lib_dirs) {
    out.comp_opts.lib_dirs.emplace_back(libd);
  }
  for (const std::string& ext : fl_res.lib_exts) {
    out.comp_opts.lib_exts.push_back(ext);
  }
  for (const std::string& f : fl_res.files) {
    out.files.emplace_back(f);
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
  ropts.xprop = in.xprop;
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
  auto resolve_cli_path = [&](std::string_view raw) -> std::filesystem::path {
    std::filesystem::path p(raw);
    if (in.cli_cwd.has_value() && p.is_relative()) {
      return *in.cli_cwd / p;
    }
    return p;
  };
  if (arg == "--top" || arg == "-top") {
    if (require_arg(arg)) {
      in.comp_opts.top_module = argv[++i];
    }
    return true;
  }
  if (arg == "--config" || arg == "-config") {
    if (require_arg(arg)) {
      in.comp_opts.config_name = argv[++i];
    }
    return true;
  }
  if (arg == "-libmap" || arg == "--libmap") {
    if (require_arg(arg)) {
      in.comp_opts.libmap_files.push_back(resolve_cli_path(argv[++i]));
    }
    return true;
  }
  if (arg == "-L") {
    if (require_arg(arg)) {
      in.comp_opts.lib_search_order.emplace_back(argv[++i]);
    }
    return true;
  }
  if (arg == "-C") {
    if (require_arg(arg)) {
      in.cli_cwd = resolve_cli_path(argv[++i]);
    }
    return true;
  }
  if (arg == "-f") {
    if (require_arg(arg)) {
      err_out = ParseFilelist(resolve_cli_path(argv[++i]), false, in);
    }
    return true;
  }
  if (arg == "-F") {
    if (require_arg(arg)) {
      err_out = ParseFilelist(resolve_cli_path(argv[++i]), true, in);
    }
    return true;
  }
  if (arg == "-v") {
    if (require_arg(arg)) {
      in.comp_opts.lib_files.push_back(resolve_cli_path(argv[++i]));
    }
    return true;
  }
  if (arg == "-y") {
    if (require_arg(arg)) {
      in.comp_opts.lib_dirs.push_back(resolve_cli_path(argv[++i]));
    }
    return true;
  }
  if (arg.starts_with("+libext+")) {
    SplitPlusList(arg.substr(8),
                  [&](std::string_view ext) { in.comp_opts.lib_exts.emplace_back(ext); });
    return true;
  }
  if (arg == "-I") {
    if (require_arg(arg)) {
      in.comp_opts.include_dirs.push_back(resolve_cli_path(argv[++i]));
    }
    return true;
  }
  if (arg.starts_with("+incdir+")) {
    SplitPlusList(arg.substr(8), [&](std::string_view d) {
      in.comp_opts.include_dirs.push_back(resolve_cli_path(d));
    });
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
    SplitPlusList(arg.substr(8),
                  [&](std::string_view d) { ParseKeyValue(d, in.comp_opts.defines); });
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
  if (arg.starts_with('+') && arg.size() > 1) {
    in.plusargs.emplace_back(arg.substr(1));
    return true;
  }
  std::string_view budget_val;
  if (MatchBudgetFlag(argc, argv, i, "--max-macro-expansions", "-max-macro-expansions", budget_val,
                      err_out)) {
    if (err_out.has_value()) {
      auto parsed = ParseBudgetU64("--max-macro-expansions", budget_val);
      if (!parsed.has_value()) {
        err_out = std::unexpected(std::move(parsed).error());
      } else {
        in.comp_opts.max_macro_expansions = *parsed;
      }
    }
    return true;
  }
  if (MatchBudgetFlag(argc, argv, i, "--max-expanded-mb", "-max-expanded-mb", budget_val,
                      err_out)) {
    if (err_out.has_value()) {
      auto parsed = ParseBudgetU64("--max-expanded-mb", budget_val);
      if (!parsed.has_value()) {
        err_out = std::unexpected(std::move(parsed).error());
      } else {
        constexpr uint64_t kMaxMiB = std::numeric_limits<size_t>::max() / (1024ULL * 1024ULL);
        if (*parsed > kMaxMiB) {
          err_out = std::unexpected(svpp::Error::Make(
              svpp::ErrorCode::kInvalidOption,
              fmt::format("value '{}' out of range for '--max-expanded-mb'", budget_val)));
        } else {
          in.comp_opts.max_expanded_bytes = static_cast<size_t>(*parsed) * 1024ULL * 1024ULL;
        }
      }
    }
    return true;
  }
  if (arg == "-vcs-compat" || arg == "--vcs-compat") {
    in.comp_opts.vcs_compat_ops = true;
    return true;
  }
  if (arg == "-mfcu" || arg == "--mfcu") {
    in.comp_opts.cu_mode = svpp::frontend::CompilationUnitMode::kMfcu;
    return true;
  }
  if (arg == "-sfcu" || arg == "--sfcu") {
    in.comp_opts.cu_mode = svpp::frontend::CompilationUnitMode::kSfcu;
    return true;
  }
  if (arg == "--xprop" || arg.starts_with("--xprop=")) {
    std::string_view val;
    if (arg == "--xprop") {
      if (!require_arg(arg)) {
        return true;
      }
      val = argv[++i];
    } else {
      val = arg.substr(8u);
    }
    const auto parsed = svpp::sim::ParseXPropMode(val);
    if (!parsed.has_value()) {
      err_out = std::unexpected(
          svpp::Error::Make(svpp::ErrorCode::kInvalidOption,
                            fmt::format("invalid --xprop '{}' (expected off|tmerge|xmerge)", val)));
    } else {
      in.xprop.mode = *parsed;
    }
    return true;
  }
  if (arg == "--xprop-scope" || arg.starts_with("--xprop-scope=")) {
    if (arg == "--xprop-scope") {
      if (require_arg(arg)) {
        in.xprop.scopes.emplace_back(argv[++i]);
      }
    } else {
      in.xprop.scopes.emplace_back(arg.substr(14u));
    }
    return true;
  }
  if (arg == "--xprop-module" || arg.starts_with("--xprop-module=")) {
    if (arg == "--xprop-module") {
      if (require_arg(arg)) {
        in.xprop.modules.emplace_back(argv[++i]);
      }
    } else {
      in.xprop.modules.emplace_back(arg.substr(15u));
    }
    return true;
  }
  if (arg == "--xprop-exclude" || arg.starts_with("--xprop-exclude=")) {
    if (arg == "--xprop-exclude") {
      if (require_arg(arg)) {
        in.xprop.exclude.emplace_back(argv[++i]);
      }
    } else {
      in.xprop.exclude.emplace_back(arg.substr(16u));
    }
    return true;
  }
  if (arg == "--xprop-clock" || arg.starts_with("--xprop-clock=")) {
    std::string_view val;
    if (arg == "--xprop-clock") {
      if (!require_arg(arg)) {
        return true;
      }
      val = argv[++i];
    } else {
      val = arg.substr(14u);
    }
    if (val == "on" || val == "ON" || val == "1" || val == "true") {
      in.xprop.clock_edges = true;
    } else if (val == "off" || val == "OFF" || val == "0" || val == "false") {
      in.xprop.clock_edges = false;
    } else {
      err_out = std::unexpected(
          svpp::Error::Make(svpp::ErrorCode::kInvalidOption,
                            fmt::format("invalid --xprop-clock '{}' (expected on|off)", val)));
    }
    return true;
  }
  if (arg == "--xprop-warn-2state") {
    in.xprop.warn_two_state = true;
    return true;
  }
  if (TryConsumeRuntimeLimitOption(argc, argv, i, in.limits, err_out)) {
    return true;
  }
  return false;
}

svpp::Result<uint64_t> ParseBudgetU64(std::string_view flag, std::string_view raw) {
  if (raw.empty()) {
    return std::unexpected(svpp::Error::Make(svpp::ErrorCode::kInvalidOption,
                                             fmt::format("missing value for '{}'", flag)));
  }
  uint64_t val = 0;
  const char* begin = raw.data();
  const char* end = raw.data() + raw.size();
  const auto [ptr, ec] = std::from_chars(begin, end, val, 10);
  if (ec != std::errc{} || ptr != end) {
    return std::unexpected(
        svpp::Error::Make(svpp::ErrorCode::kInvalidOption,
                          fmt::format("invalid unsigned integer '{}' for '{}'", raw, flag)));
  }
  return val;
}

bool MatchBudgetFlag(int argc, char** argv, int& i, std::string_view f1, std::string_view f2,
                     std::string_view& val_out, svpp::Status& err_out) {
  const std::string_view arg(argv[i]);
  for (const std::string_view flag : {f1, f2}) {
    if (arg == flag) {
      if (i + 1 >= argc) {
        err_out = std::unexpected(
            svpp::Error::Make(svpp::ErrorCode::kInvalidOption,
                              fmt::format("missing argument for option '{}'", flag)));
        return true;
      }
      val_out = argv[++i];
      return true;
    }
    if (arg.size() > flag.size() && arg.starts_with(flag) && arg[flag.size()] == '=') {
      val_out = arg.substr(flag.size() + 1u);
      return true;
    }
  }
  return false;
}

void SplitPlusList(std::string_view rest, auto&& fn) {
  size_t pos = 0;
  while (pos <= rest.size()) {
    const size_t plus = rest.find('+', pos);
    const std::string_view part =
        (plus == std::string_view::npos) ? rest.substr(pos) : rest.substr(pos, plus - pos);
    if (!part.empty()) {
      fn(part);
    }
    if (plus == std::string_view::npos) {
      break;
    }
    pos = plus + 1u;
  }
}

}  // namespace svpp::cli
