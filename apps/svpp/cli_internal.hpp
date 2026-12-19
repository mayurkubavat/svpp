// Shared CLI contracts. ParsedInputs feeds compilation and simulation.
// ClassifyRun supplies run, stats, batch and JUnit verdicts from the same result.
#pragma once

#include <yyjson.h>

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
#include "svpp/frontend/lower.hpp"
#include "svpp/ir/design.hpp"
#include "svpp/sim/kernel.hpp"
#include "svpp/sim/lp_port.hpp"
#include "svpp/wavedb/wavedb.hpp"

namespace svpp::cli {

inline constexpr std::string_view kSvppVersion = "1.12.0";

struct DiagCliOptions {
  svpp::DiagnosticFormat format = svpp::DiagnosticFormat::kHuman;
  bool explicit_format = false;
};

struct ParsedInputs {
  svpp::frontend::CompileOptions comp_opts;
  DiagCliOptions diag_opts;
  std::vector<std::filesystem::path> files;
  std::vector<std::filesystem::path> sv_libs;
  std::vector<std::filesystem::path> vpi_libs;
  std::optional<std::filesystem::path> upf_path;
  std::string lp_lint_str = "warn";
  std::string lp_corrupt_str = "x";
  uint64_t lp_seed = 0x5EED1801ULL;
  std::optional<std::filesystem::path> lp_ucis_path;
  std::vector<std::string> plusargs;
  std::optional<svpp::ir::TimescaleInfo> timescale_override;
  bool enable_uvm = false;
  std::optional<std::filesystem::path> cli_cwd;
  RuntimeLimitOptions limits;
  svpp::sim::XPropOptions xprop;
};

struct RecordedSim {
  svpp::ir::SimDesign design;
  svpp::wavedb::WaveDb wavedb;
  svpp::sim::RunResult run_result;
};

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

RunOutcome ClassifyRun(const svpp::ir::SimDesign& design, const svpp::sim::RunResult& res);
const char* VerdictName(RunVerdict verdict);
std::string FormatRunJson(const svpp::sim::RunResult& res, std::string_view backend_name,
                          const RunOutcome& outcome, const svpp::Error* strict_error);
std::string FormatStatsJson(const svpp::ir::SimDesign& design, const svpp::sim::RunResult& res,
                            std::string_view backend_name, const RunOutcome& outcome);
std::string FormatErrorJson(const svpp::Error& err);
void ParseKeyValue(std::string_view kv, std::unordered_map<std::string, std::string>& out);

svpp::Result<std::unique_ptr<svpp::sim::PowerIntentEngine>> MakePowerEngineIfConfigured(
    const ParsedInputs& in);
svpp::Status ParseFilelist(const std::filesystem::path& fl_path, bool relative_to_filelist,
                           ParsedInputs& out, uint32_t depth = 0);
svpp::Result<RecordedSim> CompileAndRecord(const ParsedInputs& in,
                                           std::optional<uint64_t> max_time);
svpp::Result<svpp::wavedb::WaveDb> LoadWaveDbFromPath(const std::filesystem::path& p,
                                                      const svpp::frontend::CompileOptions& copts,
                                                      std::optional<uint64_t> max_time,
                                                      const RuntimeLimitOptions& limits = {});
bool TryConsumeDiagOption(int argc, char** argv, int& i, ParsedInputs& in, svpp::Status& err_out);
void PrintDiagnostics(const svpp::DiagnosticBag& bag, const svpp::lang::SourceManager* sources,
                      const DiagCliOptions& opts, bool legacy_json_mode,
                      bool to_stdout_on_structured);
void PrintCliError(const svpp::Error& err, const DiagCliOptions& opts, bool legacy_json_mode);
bool TryConsumeCommonOption(int argc, char** argv, int& i, ParsedInputs& in,
                            std::optional<uint64_t>& max_time, svpp::Status& err_out);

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
svpp::Result<svpp::ir::TimescaleInfo> ParseTimescaleFlag(std::string_view spec);
int RunInteractiveConsole(svpp::ir::SimDesign& design, svpp::sim::Kernel& kernel,
                          svpp::wavedb::WaveDb& wavedb, std::istream& in, std::ostream& out);

}  // namespace svpp::cli
