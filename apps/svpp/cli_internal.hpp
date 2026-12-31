/// @file cli_internal.hpp
/// @brief Shared internal CLI data contracts, argument parsing helpers, JSON formatters,
///        simulation session bootstrap, and subcommand entry points (`apps/svpp`).
///
/// Architectural invariants:
///   - `ParsedInputs` feeds compilation and simulation uniformly across all subcommands.
///   - `ClassifyRun` supplies `run`, `stats`, `batch`, and JUnit verdicts from one source of truth.
///   - `CliSimSession` declares all hooks, recorders, and leaf engines BEFORE `kernel` and
///     `vpi` AFTER `kernel` so `vpi` detaches first, then `kernel`, then hooks/engines.

#pragma once

#include <yyjson.h>

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "runtime_limits.hpp"
#include "svpp/base/diagnostic.hpp"
#include "svpp/base/error.hpp"
#include "svpp/dpi/dpi.hpp"
#include "svpp/frontend/lower.hpp"
#include "svpp/ir/design.hpp"
#include "svpp/sim/code_coverage.hpp"
#include "svpp/sim/cov_port.hpp"
#include "svpp/sim/crv_port.hpp"
#include "svpp/sim/kernel.hpp"
#include "svpp/sim/lp_port.hpp"
#include "svpp/vpi/vpi.hpp"
#include "svpp/wavedb/fst.hpp"
#include "svpp/wavedb/wavedb.hpp"

namespace svpp::cli {

inline constexpr std::string_view kSvppVersion = "1.15.0";

struct DiagCliOptions {
  svpp::DiagnosticFormat format = svpp::DiagnosticFormat::kHuman;
  bool explicit_format = false;
  bool list_diagnostics = false;
  bool waiver_report = false;
};

/// Parsed command-line or filelist SDF annotation specification (`-sdf`, `-sdfmin`, `-sdfmax`,
/// `-sdftyp`).
struct CliSdfSpec {
  std::filesystem::path path;
  std::string scope_path;
  std::optional<svpp::ir::MtmCorner> corner;
};

struct ParsedInputs {
  svpp::frontend::CompileOptions comp_opts;
  DiagCliOptions diag_opts;
  std::vector<std::filesystem::path> files;
  std::vector<std::filesystem::path> sv_libs;
  std::vector<std::filesystem::path> sv_roots;
  std::optional<std::filesystem::path> dpi_export_stub_out;
  std::vector<std::filesystem::path> vpi_libs;
  std::optional<std::filesystem::path> upf_path;
  std::string lp_lint_str = "warn";
  std::string lp_corrupt_str = "x";
  uint64_t lp_seed = 0x5EED1801ULL;
  std::optional<std::filesystem::path> lp_ucis_path;
  std::vector<std::string> plusargs;
  std::vector<CliSdfSpec> sdf_specs;
  std::optional<uint32_t> seed;
  bool enable_uvm = false;
  bool enable_uvm_2020 = false;
  bool enable_uvm_ms = false;
  std::optional<std::filesystem::path> uvm_home;
  std::optional<std::filesystem::path> cli_cwd;
  std::optional<std::filesystem::path> log_path;
  bool compile_only = false;
  bool run_after_build = false;
  bool emit_kdb = false;
  bool quiet_mode = false;
  std::optional<std::filesystem::path> build_out_path;
  std::optional<std::filesystem::path> build_dir;
  std::optional<std::filesystem::path> setup_path;
  std::optional<std::filesystem::path> cm_hier_path;
  std::vector<std::filesystem::path> c_sources;
  std::vector<std::string> c_flags;
  std::vector<std::string> ld_flags;
  bool compat_code_cov = false;
  std::optional<std::string> compat_cm_dir;
  std::optional<std::string> compat_cm_name;
  std::optional<std::string> compat_cov_test;
  std::optional<uint64_t> filelist_finish_time;
  std::optional<std::filesystem::path> ir_cache_path;
  std::optional<std::filesystem::path> ir_cache_dir;
  bool require_ir_cache = false;
  RuntimeLimitOptions limits;
  svpp::sim::XPropOptions xprop;
  svpp::sim::InitRegConfig initreg;
};

struct RecordedSim {
  svpp::ir::SimDesign design;
  svpp::wavedb::WaveDb wavedb;
  svpp::sim::RunResult run_result;
};

/// Configuration for `BootstrapCliSimSession`.
struct CliSimBootstrapOptions {
  bool sim_only = false;
  uint32_t crv_seed = 1u;
  std::string solver_name = "z3";
  bool enable_code_cov = false;
  std::optional<std::filesystem::path> restart_ckpt_path;
  std::optional<std::filesystem::path> fst_path;
  svpp::wavedb::FstDumpFilter fst_filter;
  bool attach_fst_recorder = true;
  bool attach_vpi_session = false;
};

/// Owns a simulation `Kernel` together with its engines, DPI runtime, FST recorder, and optional
/// VPI session in strict safe-teardown order (`vpi` detaches first, then `kernel`, then hooks).
struct CliSimSession {
  // Declared BEFORE `kernel` so reverse-order destruction tears down `kernel` before hooks/engines.
  std::unique_ptr<svpp::sim::PowerIntentEngine> lp_engine;
  std::unique_ptr<svpp::sim::ConstraintSolver> crv_solver;
  std::unique_ptr<svpp::sim::CoverageCollector> cov_collector;
  std::unique_ptr<svpp::sim::CodeCoverageCollector> code_cov;
  svpp::dpi::DpiRuntime dpi;
  svpp::wavedb::FstWriter fst_writer;
  std::unique_ptr<svpp::wavedb::FstRecorder> fst_rec;
  std::unique_ptr<svpp::sim::Kernel> kernel;
  // Declared AFTER `kernel` so `vpi` detaches its PhaseHook/UvmHdlHook while `kernel` is alive.
  std::unique_ptr<svpp::vpi::VpiSession> vpi;

  CliSimSession() = default;
  ~CliSimSession();

  CliSimSession(const CliSimSession&) = delete;
  CliSimSession& operator=(const CliSimSession&) = delete;
};

svpp::Status BootstrapCliSimSession(svpp::ir::SimDesign& design, const ParsedInputs& in,
                                    const svpp::sim::RunOptions& run_opts,
                                    const CliSimBootstrapOptions& bopts, CliSimSession& out);

/// Compiles `in.files` and emits concise `[sv++ compile] stage=...` progress lines to `stderr`
/// during `-c` compile-only runs (or when `SVPP_COMPILE_PROGRESS=1`) in human non-quiet mode.
svpp::frontend::CompileResult CompileFilesWithProgress(const ParsedInputs& in,
                                                       bool structured_output);

svpp::Result<svpp::sim::RunResult> RunWithOptionalVpi(svpp::ir::SimDesign& design,
                                                      svpp::sim::Kernel& kernel,
                                                      const ParsedInputs& in, int argc, char** argv,
                                                      std::string& vpi_log_out);

inline void AddTopModule(svpp::frontend::CompileOptions& opts, std::string_view top) {
  if (top.empty()) {
    return;
  }
  std::string s(top);
  if (std::ranges::find(opts.top_modules, s) == opts.top_modules.end()) {
    opts.top_modules.push_back(s);
  }
  if (!opts.top_module.has_value()) {
    opts.top_module = std::move(s);
  }
}

void PrintBriefUsage();
void PrintHelp();
std::string WriteMut(yyjson_mut_doc* doc);

// The run verdict is independent of command success and of how the kernel stopped.
enum class RunVerdict : uint8_t { kPass, kFail, kIncomplete };

struct RunOutcome {
  RunVerdict verdict;
  std::string detail;
  bool uvm_report_errors = false;
  std::optional<svpp::sim::AssertionEvent> first_failure;
  std::string failure_file;
  uint32_t failure_line = 0;
};

RunOutcome ClassifyRun(const svpp::ir::SimDesign& design, const svpp::sim::RunResult& res,
                       std::optional<bool> uvm_report_errors_override = std::nullopt);
const char* VerdictName(RunVerdict verdict);
[[nodiscard]] int ExitCodeForRun(const RunOutcome& outcome, bool strict_time_limit_hit) noexcept;
void EmitRunVerdictStderr(const svpp::sim::RunResult& res, const RunOutcome& outcome,
                          bool has_save_ckpt, bool quiet_mode);
std::string FormatRunJson(const svpp::sim::RunResult& res, std::string_view backend_name,
                          const RunOutcome& outcome, const svpp::Error* strict_error);
std::string FormatStatsJson(const svpp::ir::SimDesign& design, const svpp::sim::RunResult& res,
                            std::string_view backend_name, const RunOutcome& outcome);
std::string FormatErrorJson(const svpp::Error& err);
void ParseKeyValue(std::string_view kv, std::unordered_map<std::string, std::string>& out);

/// Strictly parses an unsigned 64-bit decimal integer (rejecting empty, trailing garbage, or
/// overflow).
[[nodiscard]] svpp::Result<uint64_t> ParseCliU64(std::string_view flag, std::string_view raw);

/// Strictly parses an unsigned 32-bit decimal integer.
[[nodiscard]] svpp::Result<uint32_t> ParseCliU32(std::string_view flag, std::string_view raw);

/// Resolves a CLI path against optional `-C` working directory when relative.
[[nodiscard]] std::filesystem::path ResolveCliPath(
    const std::optional<std::filesystem::path>& cli_cwd, std::string_view raw);

/// Resolves the canonical path to the running `svpp` executable across macOS, Linux, and Windows.
[[nodiscard]] std::filesystem::path ResolveSelfExecutablePath(const char* argv0);

svpp::Result<std::unique_ptr<svpp::sim::PowerIntentEngine>> MakePowerEngineIfConfigured(
    const ParsedInputs& in);
svpp::Status ParseFilelist(const std::filesystem::path& fl_path, bool relative_to_filelist,
                           ParsedInputs& out);
svpp::Result<RecordedSim> CompileAndRecord(const ParsedInputs& in,
                                           std::optional<uint64_t> max_time);
svpp::Result<svpp::wavedb::WaveDb> LoadWaveDbFromPath(const std::filesystem::path& p,
                                                      const svpp::frontend::CompileOptions& copts,
                                                      std::optional<uint64_t> max_time,
                                                      const RuntimeLimitOptions& limits = {});
svpp::Status ApplyOrderedDiagFlag(std::string_view flag, svpp::frontend::CompileOptions& comp_opts);
bool TryConsumeDiagOption(int argc, char** argv, int& i, ParsedInputs& in, svpp::Status& err_out);
void PrintDiagnosticCatalog(const DiagCliOptions& opts, bool legacy_json_mode);
void PrintWaiverReportIfRequested(const svpp::DiagnosticBag& bag, const DiagCliOptions& opts);
void PrintDiagnostics(const svpp::DiagnosticBag& bag, const svpp::lang::SourceManager* sources,
                      const DiagCliOptions& opts, bool legacy_json_mode,
                      bool to_stdout_on_structured);
void PrintCliError(const svpp::Error& err, const DiagCliOptions& opts, bool legacy_json_mode);
/// Controls which subcommand-sensitive compatibility flags are active during parsing.
struct CompatOptionPolicy {
  bool allow_compile_only = false;  ///< Enable `-c` / `-compile` / `--compile`.
  bool allow_quiet = false;         ///< Enable `-q` / `-quiet` / `--quiet`.
  bool allow_build_out = false;     ///< Enable `-o <out>` build-output compat switch (1-step only).
  bool allow_ir_cache = false;  ///< Enable `--ir-cache`, `--ir-cache-dir`, `--require-ir-cache`.
  bool allow_require_ir_cache = false;  ///< Enable `--require-ir-cache` (e.g. `sv++ simulate`).
};

inline constexpr CompatOptionPolicy kMainCompatPolicy{
    .allow_compile_only = true,
    .allow_quiet = true,
    .allow_build_out = true,
    .allow_ir_cache = true,
};

bool TryConsumeCommonOption(int argc, char** argv, int& i, ParsedInputs& in,
                            std::optional<uint64_t>& max_time, svpp::Status& err_out,
                            CompatOptionPolicy compat_policy = {});

struct JunitTestCase {
  std::string classname;
  std::string name;
  RunVerdict verdict;
  uint64_t wall_us = 0;
  std::string failure_message;
  std::string stdout_text;
};

svpp::Status WriteJunitReport(const std::filesystem::path& out_path, std::string_view suite_name,
                              const std::vector<JunitTestCase>& cases);
int HandleBatchSubcommand(int argc, char** argv);
int HandleCheckSubcommand(int argc, char** argv);
int HandleEvidenceSubcommand(std::string_view subcmd, int argc, char** argv);
int HandleDiagnoseSubcommand(int argc, char** argv);
int HandleCosimSubcommand(int argc, char** argv);
int HandleCocotbSubcommand(int argc, char** argv);
int HandleCovMergeSubcommand(int argc, char** argv);
int HandleCovReportSubcommand(int argc, char** argv);
int HandleStudioSubcommand(int argc, char** argv);
int HandleKdbDumpSubcommand(int argc, char** argv);
int HandleReplayCexSubcommand(int argc, char** argv);
int HandleAnalyzeSubcommand(int argc, char** argv);
int HandleElaborateSubcommand(int argc, char** argv);
int HandleSimulateSubcommand(int argc, char** argv);
int HandleDevMcpSubcommand(int argc, char** argv);
svpp::Result<svpp::ir::TimescaleInfo> ParseTimescaleFlag(std::string_view spec);
struct CovUvmCliOptions;

/// One ordered Tcl CLI action (`-input <file>`, `-input @<cmd>`, or `-do <file|cmd>`).
struct TclAction {
  enum class Kind : uint8_t {
    kInputFile = 0,
    kDoCmdOrFile = 1,
    kInlineCmd = 2,
  };
  Kind kind = Kind::kInputFile;
  std::string value;
};

/// Options controlling embedded Tcl simulation scripting (`-input`, `-do`, `-ucli`, `-tcl`).
struct TclCliOptions {
  std::vector<TclAction> actions;
  std::string flavor = "auto";
  bool explicit_flavor = false;
  bool ucli_mode = false;
  bool interactive_tcl = false;
  bool any_tcl_flag = false;

  [[nodiscard]] bool Active() const noexcept {
    return !actions.empty() || interactive_tcl || ucli_mode;
  }
};

/// Optional outputs and runtime context forwarded into `RunTclControlSession`.
struct TclSessionContext {
  const std::optional<std::filesystem::path>* vcd_path = nullptr;
  const std::optional<std::filesystem::path>* fst_path = nullptr;
  const std::optional<std::filesystem::path>* save_ckpt_path = nullptr;
  const std::optional<std::filesystem::path>* cov_out_path = nullptr;
  const std::optional<std::filesystem::path>* junit_path = nullptr;
  const std::optional<std::filesystem::path>* first_user_file = nullptr;
  const CovUvmCliOptions* cov_uvm_opts = nullptr;
  const ScopedSignalStopGuard* sig_guard = nullptr;
  std::string_view backend_name = "scalar";
  bool json_mode = false;
  bool stats_json = false;
  bool quiet_mode = false;
};

/// Consumes one Tcl CLI flag (`-ucli`, `-tcl`, `--tcl`, `-input`, `--input`, `--input=...`,
/// `-do`, `--do`, `--do=...`, `--tcl-flavor`, `--tcl-flavor=...`).
[[nodiscard]] bool TryConsumeTclOption(int argc, char** argv, int& i, TclCliOptions& tcl_opts,
                                       std::string& err);

/// Consumes `-i <script>` as a unified Tcl input file when `-ucli` is active (before or after `-i`)
/// and the following argument is clearly a non-flag, non-SV script file.
[[nodiscard]] bool TryConsumeUcliInputShortFlag(int argc, char** argv, int& i,
                                                bool has_design_input, bool ucli_active,
                                                TclCliOptions& tcl_opts, std::string& err);

/// Validates Tcl CLI options and enforces early `SVPP_ENABLE_TCL=OFF` rejection.
[[nodiscard]] svpp::Status ValidateTclCliOptions(const TclCliOptions& tcl_opts);

int RunTclControlSession(svpp::ir::SimDesign& design, CliSimSession& sess, const ParsedInputs& in,
                         const TclCliOptions& tcl_opts, const TclSessionContext& ctx);

int RunInteractiveConsole(svpp::ir::SimDesign& design, svpp::sim::Kernel& kernel,
                          svpp::wavedb::WaveDb& wavedb, std::istream& in, std::ostream& out);

/// Executes an interactive console session with optional FST, VPI, and checkpoint persistence.
int RunCliInteractiveSession(svpp::ir::SimDesign& design, CliSimSession& sess,
                             const ParsedInputs& in, const svpp::sim::RunOptions& run_opts,
                             const std::optional<std::filesystem::path>& fst_path,
                             const std::optional<std::filesystem::path>& save_ckpt_path,
                             bool structured_json);

}  // namespace svpp::cli
