// =============================================================================
// svpp/frontend/lower.hpp — Lowering `svpp_lang::ElaboratedDesign` -> `svpp_ir::SimDesign`
// =============================================================================
//
// HOW THIS MODULE WORKS
// ---------------------
// `svpp_frontend` bridges the compiler frontend (`libs/svpp_lang`) and the
// format-neutral simulation IR (`libs/svpp_ir`). It is the ONLY library that
// imports both `svpp/lang/*` and `svpp/ir/*`.
//
// Key lowering transformations:
//   1. Flattens elaborated module/interface instances into dense `ScopeId`,
//      `SignalId`, `ArrayId`, and `NetId` tables.
//   2. Resolves bidirectional `inout` port bindings (full, slice, concat, and
//      multi-level `.*` hierarchies) directly to shared multi-driver `SimNet`s
//      with IEEE 1800 §23.3.3.2 `tri0`/`tri1` pull propagation.
//   3. Lowers packed struct field reads, writes, bit/part-selects, and `'{...}`
//      assignment patterns into exact LSB-zero bit slices and concatenations.
//   4. Lowers package & instance `function`/`task` bodies (including `static`
//      locals backed by persistent `SignalId`s and `output`/`inout`/`ref` args).
//   5. Extracts complete read-signal sensitivity sets (including module signals
//      captured by functions invoked from continuous `assign`s).
// =============================================================================

#pragma once

#include <filesystem>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

#include "svpp/base/error.hpp"
#include "svpp/ir/design.hpp"
#include "svpp/lang/elab.hpp"
#include "svpp/lang/parser.hpp"
#include "svpp/lang/preprocessor.hpp"
#include "svpp/lang/source.hpp"

namespace svpp::frontend {

/// End-to-end compile options (preprocessor + parser feature flags + elaboration).
struct CompileOptions {
  std::vector<std::filesystem::path> include_dirs;
  std::unordered_map<std::string, std::string> defines;
  std::optional<std::string> top_module;
  std::unordered_map<std::string, std::string> param_overrides;
  lang::FeatureFlags features{};
};

/// Lowers an already-elaborated `ElaboratedDesign` into an immutable `SimDesign`.
[[nodiscard]] Result<ir::SimDesign> LowerToIr(const lang::SourceManager& sources,
                                              const lang::ElaboratedDesign& elaborated);

/// Compiles one or more SystemVerilog source files on disk directly into `SimDesign`.
[[nodiscard]] Result<ir::SimDesign> CompileFiles(const std::vector<std::filesystem::path>& files,
                                                 const CompileOptions& options = {});

/// Compiles an in-memory SystemVerilog source string directly into `SimDesign`.
[[nodiscard]] Result<ir::SimDesign> CompileString(std::string virtual_path, std::string content,
                                                  const CompileOptions& options = {});

}  // namespace svpp::frontend
