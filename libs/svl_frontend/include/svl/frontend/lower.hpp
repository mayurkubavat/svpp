// =============================================================================
// svl/frontend/lower.hpp — Lowering `svl_lang::ElaboratedDesign` -> `svl_ir::SimDesign`
// =============================================================================
//
// HOW THIS MODULE WORKS
// ---------------------
// `svl_frontend` bridges the compiler frontend (`libs/svl_lang`) and the
// format-neutral simulation IR (`libs/svl_ir`). It is the ONLY library that
// imports both `svl/lang/*` and `svl/ir/*`.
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

#include "svl/base/error.hpp"
#include "svl/ir/design.hpp"
#include "svl/lang/elab.hpp"
#include "svl/lang/parser.hpp"
#include "svl/lang/preprocessor.hpp"
#include "svl/lang/source.hpp"

namespace svl::frontend {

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

}  // namespace svl::frontend
