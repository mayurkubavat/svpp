/// @file cli_compat.hpp
/// @brief Unified drop-in CLI compatibility layer: seed flags, glued/`=` option parity,
///        language edition switches, DPI `-sv_root`/`-sv_liblist`, SDF/GLS/coverage/X-prop/UPF
///        compatibility flags, filelist result wiring, and cross-platform executable discovery
///        (`apps/svpp`).

#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "cli_internal.hpp"
#include "sv/query/filelist.hpp"
#include "sv/syntax/edition.hpp"

namespace svpp::cli {

/// Pre-scans `argv[start_idx..argc)` (stopping at `--`) for `--json`, `--stats-json`, and
/// `--diag-format` so early CLI parse errors respect structured output modes.
void PreScanOutputFlags(int argc, char** argv, int start_idx, bool& json_mode, bool& stats_json,
                        DiagCliOptions& diag_opts);

/// Pre-scans `argv[start_idx..argc)` (stopping at `--`) for an exact flag token.
[[nodiscard]] bool PreScanHasFlag(int argc, char** argv, int start_idx, std::string_view flag);

/// Draws a non-zero 32-bit random seed from OS entropy with a steady-clock mix fallback.
[[nodiscard]] uint32_t DrawRandomSeed32();

/// Parses a numeric 32-bit seed or `random` / `automatic`.
[[nodiscard]] svpp::Result<uint32_t> ParseSeedToken(std::string_view flag, std::string_view raw);

/// Consumes unified seed flags (`--seed`, `-seed`, `-svseed`, `-sv_seed`, `+ntb_random_seed=`,
/// `+ntb_random_seed_automatic`).
[[nodiscard]] bool TryConsumeSeedOption(int argc, char** argv, int& i,
                                        std::optional<uint32_t>& seed_out,
                                        std::vector<std::string>& plusargs_out,
                                        svpp::Status& err_out);

/// Resolves a CLI library path against `-C` only when it contains a directory separator.
[[nodiscard]] std::filesystem::path ResolveCliLibPath(
    const std::optional<std::filesystem::path>& cli_cwd, std::string_view raw);

/// Maps standard language edition tokens (`sverilog`, `sv`, `sv09`, `sv12`, `sv17`, `sv23`,
/// `v2k`, `v95`, `v2001`, or IEEE specifier strings) to `sv::syntax::LrmEdition`.
[[nodiscard]] std::optional<sv::syntax::LrmEdition> ParseLrmEditionCompat(std::string_view token);

/// Parses an SDF CLI or filelist specification (`[min|typ|max:][scope=]file.sdf` or
/// `[min|typ|max:]scope:file.sdf`).
[[nodiscard]] svpp::Result<CliSdfSpec> ParseSdfCliSpec(
    std::string_view spec, std::optional<svpp::ir::MtmCorner> forced_corner,
    const std::optional<std::filesystem::path>& base_dir);

/// Parses a DPI shared-library bootstrap file (`-sv_liblist`) and appends entries to `sv_libs_out`.
[[nodiscard]] svpp::Status LoadSvLiblistFile(const std::filesystem::path& path,
                                             std::vector<std::filesystem::path>& sv_roots,
                                             std::vector<std::filesystem::path>& sv_libs_out);

/// Rejects C/C++ source files passed as positional SV inputs with an actionable `-sv_lib` hint.
[[nodiscard]] svpp::Status CheckPositionalNotCSource(std::string_view raw);

/// Detects a positional C/C++/object file: if it exists on disk, collects it into `c_sources_out`
/// for automatic DPI compilation; if missing, returns an exit-3 diagnostic referencing `-sv_lib`.
[[nodiscard]] bool TryConsumeExistingCSourceArg(std::string_view raw,
                                                const std::optional<std::filesystem::path>& cli_cwd,
                                                std::vector<std::filesystem::path>& c_sources_out,
                                                svpp::Status& err_out);

/// Parses `-D` / `+define+` macro entry, rejecting empty keys; bare `FOO` defines empty text `""`.
[[nodiscard]] svpp::Status ParseValidatedDefine(std::string_view kv,
                                                std::unordered_map<std::string, std::string>& out);

/// Parses `-G` / `-pvalue+` parameter override, requiring non-empty `K=V`.
[[nodiscard]] svpp::Status ParseValidatedParamOverride(
    std::string_view kv, std::unordered_map<std::string, std::string>& out);

/// Consumes standard simulator compatibility flags, glued/`=` forms, language editions, DPI
/// `-sv_root`/`-sv_liblist`, coverage, X-prop/UPF, GLS/SDF, and log/quiet options.
[[nodiscard]] bool TryConsumeCompatOption(int argc, char** argv, int& i, ParsedInputs& in,
                                          const CompatOptionPolicy& policy,
                                          std::optional<uint64_t>& max_time, svpp::Status& err_out);

/// Wires all structured fields and compatibility flags from `sv::query::FilelistResult` into
/// `ParsedInputs`.
[[nodiscard]] svpp::Status ApplyFilelistResultToInputs(
    const sv::query::FilelistResult& fl_res, const std::optional<std::filesystem::path>& fl_base,
    ParsedInputs& out);

/// Merges UVM/coverage settings collected in `ParsedInputs` into `CovUvmCliOptions` and resolves
/// relative output paths against `-C`.
void SyncParsedInputsToCovUvm(const ParsedInputs& in, CovUvmCliOptions& cov_uvm_opts);

/// Selects the JUnit testcase name (honoring `+UVM_TESTNAME=`, first user SV file, top module).
[[nodiscard]] std::string ResolveJunitTestName(
    const ParsedInputs& in, const std::optional<std::filesystem::path>& first_user_file);

/// Matches a flag with a value in either `<flag> <val>` or `<flag>=<val>` syntax.
[[nodiscard]] bool MatchCliFlagValue(int argc, char** argv, int& i,
                                     std::initializer_list<std::string_view> flags,
                                     std::string_view& val_out, svpp::Status& err_out);

/// Validates `-cm` / `-coverage` metric lists (`+` or `:` separated).
[[nodiscard]] bool ValidateCoverageMetrics(std::string_view flag, std::string_view raw,
                                           svpp::Status& err_out);

/// Applies `-ntb_opts` UVM option values into `ParsedInputs`.
[[nodiscard]] svpp::Status ApplyNtbOptsValue(std::string_view val, ParsedInputs& in);

/// Applies runtime finish tick plusarg (`+vcs+finish+<T>`) into optional `max_time`.
[[nodiscard]] svpp::Status ApplyRuntimeFinishPlusarg(std::string_view stripped_pa,
                                                     std::optional<uint64_t>& max_time);

/// Copies process `argv[0..argc)` into `run_opts.raw_argv` and appends `"+" + pa` for any
/// filelist or synthesized plusarg in `run_opts.plusargs` not already present (preserving order).
void PopulateRawArgvWithPlusargs(int argc, char** argv, svpp::sim::RunOptions& run_opts);

/// Cross-platform environment variable setter (`_putenv_s` on Windows, `setenv` on POSIX).
void SetProcessEnvVar(const char* name, const char* value);

}  // namespace svpp::cli
