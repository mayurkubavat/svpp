// =============================================================================
// studio_source_files.cpp — Resolve an attachment before replacing the source index.
// =============================================================================

#include <fmt/format.h>

#include <set>

#include "studio_source_index.hpp"
#include "sv/query/filelist.hpp"

namespace svpp::studio {
namespace {

namespace fs = std::filesystem;
using Sources = std::set<fs::path>;

bool IsSvSourceExt(const std::filesystem::path& p) {
  const std::string ext = p.extension().string();
  return ext == ".sv" || ext == ".svh" || ext == ".v" || ext == ".vh";
}

bool IsFilelistExt(const std::filesystem::path& p) {
  const std::string ext = p.extension().string();
  return ext == ".f" || ext == ".flist" || ext == ".vc";
}

bool IsSkippedDirName(std::string_view name) {
  return name.empty() || name[0] == '.' || name == "build" || name == "node_modules" ||
         name == "obj_dir" || name == "repro" || name == "csrc" || name == "simv.daidir" ||
         name == "xcelium.d" || name == "work" || name == "dist" || name == "target" ||
         name == "third_party" || name == "__pycache__";
}

Status RequireFile(const fs::path& path) {
  std::error_code ec;
  if (!fs::is_regular_file(path, ec)) {
    return std::unexpected(
        Error::Make(ErrorCode::kIo, fmt::format("Cannot attach '{}': {}", path.string(),
                                                ec ? ec.message() : "expected a regular file")));
  }
  return OkStatus();
}

Status AddSource(const fs::path& path, Sources& files) {
  SVPP_RETURN_IF_ERROR(RequireFile(path));
  if (!IsSvSourceExt(path)) {
    return std::unexpected(Error::Make(ErrorCode::kInvalidOption,
                                       fmt::format("Unsupported source file '{}'", path.string())));
  }
  std::error_code ec;
  const auto canonical = fs::canonical(path, ec);
  if (ec) {
    return std::unexpected(Error::Make(
        ErrorCode::kIo, fmt::format("Cannot resolve '{}': {}", path.string(), ec.message())));
  }
  files.insert(canonical);
  return OkStatus();
}

// Like CLI ParseFilelist, accept runtime plusargs and recognized compiler
// flags that the shared parser reports as unrecognized filelist options.
bool IsSimulatorOption(std::string_view message) {
  constexpr std::string_view prefix = "unrecognized filelist option '";
  if (!message.starts_with(prefix) || !message.ends_with('\'') || message.size() <= prefix.size()) {
    return false;
  }
  const auto flag = message.substr(prefix.size(), message.size() - prefix.size() - 1u);
  return flag.starts_with('+') || flag == "-Werror" ||
         (flag.starts_with("-Wno-") && flag.size() > 5u) || flag == "-vcs-compat" ||
         flag == "--vcs-compat";
}

Status CollectFilelist(const fs::path& path, Sources& files) {
  SVPP_RETURN_IF_ERROR(RequireFile(path));
  std::error_code ec;
  sv::query::FilelistParseOptions opts;
  opts.base_dir = fs::current_path(ec).string();
  if (ec) {
    return std::unexpected(Error::Make(
        ErrorCode::kIo,
        fmt::format("Cannot resolve working directory for '{}': {}", path.string(), ec.message())));
  }
  opts.max_depth = 16u;
  SVPP_ASSIGN_OR_RETURN(const auto parsed,
                        sv::query::ParseFilelistFile(path.string(), true, std::move(opts)));
  for (const auto& diag : parsed.diagnostics) {
    if (diag.severity == sv::DiagnosticSeverity::kError || !IsSimulatorOption(diag.message)) {
      return std::unexpected(
          Error::Make(sv::DiagnosticCodeToErrorCode(diag.code),
                      fmt::format("{}:{}: {}", diag.span.file_path, diag.span.line, diag.message)));
    }
  }
  for (const auto& list : parsed.visited_filelists) {
    SVPP_RETURN_IF_ERROR(RequireFile(list));
  }
  for (const auto& file : parsed.lib_files) {
    SVPP_RETURN_IF_ERROR(AddSource(file, files));
  }
  for (const auto& file : parsed.files) {
    SVPP_RETURN_IF_ERROR(AddSource(file, files));
  }
  return OkStatus();
}

Status CollectDirectory(const fs::path& dir, Sources& files, unsigned depth) {
  // Automatic companion discovery also uses this scan. Keep its bounded cost
  // and direct users to an explicit filelist for larger source trees.
  if (depth > 5u) {
    return std::unexpected(Error::Make(
        ErrorCode::kInvalidOption,
        fmt::format("Directory scan depth exceeded at '{}'. Attach a filelist.", dir.string())));
  }
  std::error_code ec;
  for (fs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
    const auto& path = it->path();
    const auto status = it->status(ec);
    if (ec) {
      return std::unexpected(Error::Make(
          ErrorCode::kIo, fmt::format("Cannot inspect '{}': {}", path.string(), ec.message())));
    }
    if (fs::is_directory(status) && !IsSkippedDirName(path.filename().string())) {
      SVPP_RETURN_IF_ERROR(CollectDirectory(path, files, depth + 1u));
    } else if (IsSvSourceExt(path) && !fs::is_directory(status)) {
      SVPP_RETURN_IF_ERROR(AddSource(path, files));
      if (files.size() > 400u) {
        return std::unexpected(
            Error::Make(ErrorCode::kInvalidOption,
                        fmt::format("Directory scan exceeds 400 files at '{}'. Attach a filelist.",
                                    path.string())));
      }
    }
  }
  if (ec) {
    return std::unexpected(Error::Make(
        ErrorCode::kIo, fmt::format("Cannot scan '{}': {}", dir.string(), ec.message())));
  }
  return OkStatus();
}

}  // namespace

Result<std::vector<fs::path>> SourceCodeIndex::CollectFiles(const fs::path& path) {
  Sources files;
  std::error_code ec;
  if (fs::is_directory(path, ec)) {
    SVPP_RETURN_IF_ERROR(CollectDirectory(path, files, 0u));
  } else if (IsFilelistExt(path)) {
    SVPP_RETURN_IF_ERROR(CollectFilelist(path, files));
  } else {
    SVPP_RETURN_IF_ERROR(AddSource(path, files));
  }
  if (files.empty()) {
    return std::unexpected(
        Error::Make(ErrorCode::kInvalidOption,
                    fmt::format("No SystemVerilog/Verilog files found in '{}'", path.string())));
  }
  return std::vector<fs::path>(files.begin(), files.end());
}

}  // namespace svpp::studio
