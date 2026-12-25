/// @file diag_setup.hpp
/// @brief Shared `DiagnosticBag` policy, Layer 2 TOML waiver, and Layer 3 inline pragma wiring.

#pragma once

#include <cstddef>
#include <memory>
#include <string>

#include "svpp/base/diagnostic.hpp"
#include "svpp/base/waiver.hpp"
#include "svpp/frontend/lower.hpp"

namespace svpp::frontend::detail {

/// Tracks incremental Layer 3 inline pragma scanning across newly loaded `SourceManager` files.
struct InlineWaiverScannerState {
  std::shared_ptr<InlineWaiverTable> table;
  size_t scanned_count = 0;
  bool enabled = true;

  /// Scans any newly appended files in `sources` and publishes the table to `diags`.
  void Sync(const lang::SourceManager& sources, DiagnosticBag& diags) {
    if (!enabled) {
      return;
    }
    const auto& files = sources.Files();
    if (scanned_count >= files.size() && table != nullptr) {
      if (diags.GetInlineWaivers().get() != table.get()) {
        diags.SetInlineWaivers(table);
      }
      return;
    }
    if (table == nullptr) {
      table = std::make_shared<InlineWaiverTable>();
    }
    for (; scanned_count < files.size(); ++scanned_count) {
      const lang::SourceFile& f = files[scanned_count];
      ScanInlineWaivers(f.path, f.content, *table);
    }
    diags.SetInlineWaivers(table);
  }
};

/// Builds the effective `DiagnosticFilter`, preserving ordered CLI rules while ensuring
/// programmatic `options.relax_svbind = true` demotes `E3023` unless `--strict-ieee` is set.
[[nodiscard]] inline DiagnosticFilter BuildEffectiveDiagFilter(const CompileOptions& options) {
  DiagnosticFilter filter = options.diag_filter;
  if (options.relax_svbind && !filter.strict_ieee) {
    bool has_bind_demote = false;
    for (const DiagnosticFilter::Rule& rule : filter.rules) {
      if (rule.action == DiagnosticFilter::RuleAction::kDemoteToWarning &&
          DiagnosticMatchesTarget(DiagnosticCode::kElabBindUnmatchedWildcard, rule.target)) {
        has_bind_demote = true;
        break;
      }
    }
    if (!has_bind_demote) {
      filter.rules.insert(filter.rules.begin(),
                          DiagnosticFilter::Rule{
                              .target = "bind-unmatched-wildcard",
                              .action = DiagnosticFilter::RuleAction::kDemoteToWarning,
                          });
    }
  }
  return filter;
}

/// Configures `diags` with effective filter, max errors, `SourceLookup`, Layer 2 TOML waivers,
/// and optional Layer 3 inline pragma scanner state.
inline void ConfigureDiagnosticBag(DiagnosticBag& diags, const CompileOptions& options,
                                   const lang::SourceManager* sources,
                                   InlineWaiverScannerState* inline_scanner = nullptr) {
  diags.SetFilter(BuildEffectiveDiagFilter(options));
  if (options.max_errors.has_value()) {
    diags.SetMaxErrors(*options.max_errors);
  }
  if (sources != nullptr) {
    diags.SetSourceLookup(sources->MakeSourceLookup());
  }
  if (!options.waiver_files.empty()) {
    auto waivers = std::make_shared<WaiverSet>();
    bool all_loaded = true;
    for (const std::string& wf : options.waiver_files) {
      auto loaded = LoadWaiverFile(wf);
      if (!loaded.has_value()) {
        all_loaded = false;
        const DiagnosticCode dc = (loaded.error().code == ErrorCode::kIo)
                                      ? DiagnosticCode::kIoError
                                      : DiagnosticCode::kCliUsage;
        diags.EmitError(dc, loaded.error().message, DiagnosticSpan{.file_path = wf});
      } else {
        waivers->AppendFrom(*loaded);
      }
    }
    if (all_loaded) {
      diags.SetWaiverSet(std::move(waivers));
    }
  }
  if (inline_scanner != nullptr) {
    inline_scanner->enabled = options.enable_inline_waivers;
    if (options.enable_inline_waivers && sources != nullptr) {
      inline_scanner->Sync(*sources, diags);
    }
  } else if (options.enable_inline_waivers && sources != nullptr) {
    InlineWaiverScannerState local_scanner;
    local_scanner.Sync(*sources, diags);
  }
}

}  // namespace svpp::frontend::detail
