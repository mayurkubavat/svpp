/// @file cli_format.cpp
/// @brief CLI help/usage text, deterministic JSON result/stats/error formatters, timescale parser,
///        and validated unsigned integer CLI flag parsers (`apps/svpp`).

#include <fmt/format.h>
#include <yyjson.h>

#include <cctype>
#include <charconv>
#include <cstdlib>
#include <limits>
#include <string>
#include <string_view>

#include "cli_internal.hpp"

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
      "  sv++ development-mcp [--list-tools] [--call <tool> '<json>'] [--budget-bytes <N>]\n"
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
      "  -sv_root <dir>          Add search root directory for DPI-C/VPI shared libraries\n"
      "  -sv_liblist <file>      Load DPI-C library list bootstrap file\n"
      "  --dpi-export-stub-out <path>  Emit portable C DPI-C export stub source to <path>\n"
      "  --vpi <path>            Load compiled VPI plugin (.dylib/.so)\n"
      "  --sim-only              Disable CRV & functional coverage (exit 4 on rand/covergroup)\n"
      "  --seed <N>, -seed <N>, -svseed <N|random>  Deterministic PRNG & CRV seed (default: 1)\n"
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
      "  --initreg 0|1|random    Deterministic t=0 initialization of 4-state registers\n"
      "  --initreg-seed <N>      Deterministic 64-bit seed for --initreg random (default: 1)\n"
      "  --initreg-config <file> Scope/module filtering config file for --initreg\n"
      "  --backend scalar|parallel  Execution backend (default: scalar)\n"
      "  --threads <N>           Worker threads for parallel backend (default: 4)\n"
      "  --max-time <T>          Stop simulation at time T\n"
      "  --strict-time-limit     Exit with code 5 if --max-time is reached\n"
      "{}"
      "  --max-macro-depth <N>   Preprocessor macro nesting depth limit (default: 512)\n"
      "  --max-macro-expansions <N>  Preprocessor macro expansion budget (default: 2000000, "
      "0=off)\n"
      "  --max-expanded-mb <MB>  Preprocessor expanded byte budget in MiB (default: 256, 0=off)\n"
      "  -vcs-compat             Enable legacy =?= / !?= case-equality operators\n"
      "  --vcd <path>            Write IEEE 1364 VCD waveform to <path>\n"
      "  --fst <path>            Write compressed FST waveform (zlib) to <path>\n"
      "  --fst-depth <N>         Selective $dumpvars depth for --fst (0 = all)\n"
      "  --fst-scope <scope>     Selective $dumpvars scope prefix for --fst\n"
      "  -i, --interactive       Launch interactive simulation console\n"
      "  -input <file.tcl>       Execute a Tcl simulation control script\n"
      "  -do <file.tcl|cmd>      Execute a Tcl script file or inline Tcl command\n"
      "  -ucli                   Select unified Tcl command dialect (REPL or -ucli -i <file.tcl>)\n"
      "  -tcl                    Launch interactive Tcl simulation console\n"
      "  --tcl-flavor <mode>     Tcl command flavor: auto|svpp|ucli|probe|do (default: auto)\n"
      "  --save <ckpt>           Save deterministic simulation checkpoint at pause/end\n"
      "  --restart <ckpt>        Restore simulation state from checkpoint before running\n"
      "  -timescale <u/p>        Default timescale for scopes lacking `timescale/timeunit\n"
      "  -override_timescale <u/p>  Force timescale uniformly across all scopes (e.g. 1ns/1ps)\n"
      "  -uvm, -uvm-2020, -uvm-ms  Enable built-in UVM 1.2 / 1800.2-2020 / UVM-MS package\n"
      "  -uvmhome <dir>          Use external UVM library directory\n"
      "  -l <file>, --log <file> Tee simulation output and diagnostics to <file>\n"
      "  -c, --compile           Compile and elaborate only without simulating\n"
      "  -q, --quiet             Suppress non-essential status banners\n"
      "  -mfcu                   Multi-file single compilation unit (default, IEEE §3.12.1)\n"
      "  -sfcu                   Single-file isolated compilation units (IEEE §3.12.1)\n"
      "  +<ARG>[=<VAL>]          Forward runtime plusarg to $test$plusargs/$value$plusargs\n"
      "  --diag-format=FMT       Diagnostic format: human|json|sarif (default: human)\n"
      "  -Werror                 Promote all compiler warnings to errors\n"
      "  -Wno-<id>               Suppress warning by code or slug (e.g. -Wno-W1501)\n"
      "  -Wwarn=<id>             Demote a relaxable IEEE error to a warning (e.g. -Wwarn=E3018)\n"
      "  --strict-ieee           Forbid demoting or waiving relaxable IEEE errors and strict-IEEE "
      "warnings\n"
      "  --waivers <file>        Load Layer 2 TOML diagnostic waiver file\n"
      "  --waiver-report         Print waiver rule hit/unused summary after compilation\n"
      "  --list-diagnostics      Print full diagnostic code/waivability catalog and exit\n"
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
    out.insert_or_assign(std::string(kv), std::string{});
  } else if (eq > 0u) {
    out.insert_or_assign(std::string(kv.substr(0, eq)), std::string(kv.substr(eq + 1u)));
  }
}

svpp::Result<uint64_t> ParseCliU64(std::string_view flag, std::string_view raw) {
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

svpp::Result<uint32_t> ParseCliU32(std::string_view flag, std::string_view raw) {
  SVPP_ASSIGN_OR_RETURN(const uint64_t v, ParseCliU64(flag, raw));
  if (v > std::numeric_limits<uint32_t>::max()) {
    return std::unexpected(
        svpp::Error::Make(svpp::ErrorCode::kInvalidOption,
                          fmt::format("value '{}' out of range for '{}'", raw, flag)));
  }
  return static_cast<uint32_t>(v);
}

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

}  // namespace svpp::cli
