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

#include "svl/base/error.hpp"
#include "svl/frontend/lower.hpp"
#include "svl/ir/design.hpp"
#include "svl/sim/kernel.hpp"
#include "svl/sim/lp_port.hpp"
#include "svl/wavedb/wavedb.hpp"

namespace svl::cli {

inline constexpr std::string_view kSvlVersion = "0.8.0";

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

struct RecordedSim {
  svl::ir::SimDesign design;
  svl::wavedb::WaveDb wavedb;
  svl::sim::RunResult run_result;
};

void PrintHelp();
std::string WriteMut(yyjson_mut_doc* doc);
std::string FormatRunJson(const svl::sim::RunResult& res, std::string_view backend_name);
std::string FormatStatsJson(const svl::ir::SimDesign& design, const svl::sim::RunResult& res,
                            std::string_view backend_name);
std::string FormatErrorJson(const svl::Error& err);
void ParseKeyValue(std::string_view kv, std::unordered_map<std::string, std::string>& out);

svl::Result<std::unique_ptr<svl::sim::PowerIntentEngine>> MakePowerEngineIfConfigured(
    const ParsedInputs& in);
svl::Status ParseFilelist(const std::filesystem::path& fl_path, bool relative_to_filelist,
                          ParsedInputs& out, uint32_t depth = 0);
svl::Result<RecordedSim> CompileAndRecord(const ParsedInputs& in, std::optional<uint64_t> max_time);
svl::Result<svl::wavedb::WaveDb> LoadWaveDbFromPath(const std::filesystem::path& p,
                                                    const svl::frontend::CompileOptions& copts,
                                                    std::optional<uint64_t> max_time);
bool TryConsumeCommonOption(int argc, char** argv, int& i, ParsedInputs& in,
                            std::optional<uint64_t>& max_time, svl::Status& err_out);

int HandleEvidenceSubcommand(std::string_view subcmd, int argc, char** argv);
int HandleDiagnoseSubcommand(int argc, char** argv);
int HandleCosimSubcommand(int argc, char** argv);
int HandleCocotbSubcommand(int argc, char** argv);
int HandleCovMergeSubcommand(int argc, char** argv);
int HandleCovReportSubcommand(int argc, char** argv);

}  // namespace svl::cli
