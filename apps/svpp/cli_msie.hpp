/// @file cli_msie.hpp
/// @brief MSIE-Lite primary snapshot elaboration, HREF auto-discovery, and secondary
///        overlay linking CLI helpers (`apps/svpp`).

#pragma once

#include <filesystem>
#include <optional>
#include <string>

#include "cli_internal.hpp"
#include "svpp/frontend/separate_compile.hpp"

namespace svpp::cli {

/// Parsed MSIE-Lite CLI flags for `sv++ elaborate`.
struct MsieElaborateOptions {
  std::optional<std::string> primary_top;              ///< `--primary-top <mod>`
  std::optional<std::string> primary_ref;              ///< `--primary <path_or_key>`
  std::optional<std::filesystem::path> href_path;      ///< `--href <file>`
  std::optional<std::filesystem::path> gen_href_path;  ///< `--gen-href <file>`

  [[nodiscard]] bool Active() const noexcept {
    return primary_top.has_value() || primary_ref.has_value() || href_path.has_value() ||
           gen_href_path.has_value();
  }
};

/// Consumes `--primary-top`, `--primary`, `--href`, and `--gen-href` options on `sv++ elaborate`.
[[nodiscard]] bool TryConsumeMsieElaborateOption(int argc, char** argv, int& i,
                                                 const ParsedInputs& in,
                                                 MsieElaborateOptions& opts,
                                                 svpp::Status& err_out);

/// Validates MSIE-Lite flag combinations before elaboration begins.
[[nodiscard]] svpp::Status ValidateMsieElaborateOptions(const MsieElaborateOptions& opts);

/// Executes MSIE-Lite `--gen-href`, `--primary-top`, or `--primary` elaboration mode.
/// Returns the canonical CLI exit code (`0` on success).
[[nodiscard]] int RunMsieElaborateFlow(
    const ParsedInputs& in, svpp::frontend::ElaborateSnapshotOptions& eopts,
    const MsieElaborateOptions& msie_opts,
    const std::optional<std::filesystem::path>& requested_snap_out,
    const std::optional<std::filesystem::path>& emit_native_dir, bool json_mode);

}  // namespace svpp::cli
