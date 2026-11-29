// =============================================================================
// svpp/lang/preprocessor.hpp — IEEE 1800-2023 §22 SystemVerilog Preprocessor
// =============================================================================
//
// HOW THIS MODULE WORKS
// ---------------------
// The preprocessor sits between `SourceManager` and `Parser`:
//
//   SourceFile text
//        │
//        ▼  Line-level directive handling (`define, `include, `ifdef, `timescale)
//   Expanded token stream (std::vector<Token>)
//        │  Every expanded token carries BOTH its definition site (`file`, `line`)
//        │  AND its invocation site (`expansion_file`, `expansion_line`) inside
//        │  `SourceLoc` so diagnostics & `WaveDb` trace back through macros.
//        ▼
//   Parser
//
// Supported IEEE 1800-2023 §22 directives:
//   - `` `include "file" `` / `` `include <file> `` (with cycle & depth guard)
//   - `` `define NAME body `` and `` `define NAME(a, b=1) body `` (with `\`, `` `" ``, `` `` ``)
//   - `` `undef NAME ``, `` `undefineall ``
//   - `` `ifdef `` / `` `ifndef `` / `` `elsif `` / `` `else `` / `` `endif ``
//   - `` `timescale <unit> / <precision> `` (captured into `PreprocessOutput::timescale`)
//   - `` `default_nettype ``, `` `resetall ``, `` `celldefine ``, `` `endcelldefine ``, `` `line ``
// =============================================================================

#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "svpp/base/diagnostic.hpp"
#include "svpp/base/error.hpp"
#include "svpp/lang/source.hpp"
#include "svpp/lang/token.hpp"

namespace svpp::lang {

/// Parsed `` `timescale <unit> / <precision> `` in base-10 log seconds
/// (e.g. `1ns` -> `-9`, `100ps` -> `-10`, `1ps` -> `-12`).
struct Timescale {
  int32_t unit_exp = -9;       ///< Default `1ns`.
  int32_t precision_exp = -9;  ///< Default `1ns`.

  constexpr bool operator==(const Timescale&) const noexcept = default;
};

/// Single preprocessor macro definition.
struct MacroDef {
  std::string name;
  bool function_like = false;
  std::vector<std::string> params;
  std::vector<std::optional<std::string>> defaults;
  std::string body;
  SourceLoc def_loc = SourceLoc::Unknown();
};

/// Configuration passed into `Preprocessor` (CLI `-D` / `+define+` macros).
struct PreprocessOptions {
  std::unordered_map<std::string, std::string> initial_defines;
  uint32_t max_include_depth = 64;
  uint32_t max_macro_depth = 64;
  uint64_t max_macro_expansions = 100'000;
  size_t max_expanded_bytes = size_t{1024} * size_t{1024};
  DiagnosticBag* diagnostics = nullptr;  ///< Optional multi-diagnostic collector.
};

/// Output of preprocessing one or more source files.
struct PreprocessOutput {
  std::vector<Token> tokens;
  Timescale timescale{};
  std::string default_nettype = "wire";
};

/// IEEE 1800-2023 §22 preprocessor transforming source buffers into a flat token stream.
class Preprocessor {
 public:
  Preprocessor(SourceManager& sources, PreprocessOptions options = {});

  /// Preprocesses `file_ids` in compilation-unit order, sharing macro state across files.
  [[nodiscard]] Result<PreprocessOutput> PreprocessFiles(const std::vector<uint32_t>& file_ids);

  /// Defines an object-like macro programmatically (e.g., from CLI `-DNAME=VAL`).
  void Define(std::string name, std::string body = {});

  /// Returns true if macro `name` is currently defined.
  [[nodiscard]] bool IsDefined(std::string_view name) const noexcept;

 private:
  struct CondFrame {
    bool parent_active = true;
    bool any_branch_taken = false;
    bool current_active = true;
    bool seen_else = false;
    SourceLoc loc = SourceLoc::Unknown();
  };

  [[nodiscard]] bool IsActive() const noexcept {
    return cond_stack_.empty() || cond_stack_.back().current_active;
  }

  Status EmitOrFail(DiagnosticCode code, std::string message, SourceLoc loc, uint32_t span_len = 1,
                    std::vector<std::string> suggestions = {}) const;
  Status ProcessFile(uint32_t file_id, uint32_t include_depth, std::vector<Token>& out);
  Status ExpandText(std::string_view text, uint32_t file_id, uint32_t base_offset,
                    uint32_t include_depth, uint32_t macro_depth, uint32_t exp_file,
                    uint32_t exp_line, SourceLoc macro_def_loc, std::vector<Token>& out);
  Status HandleDirective(std::string_view text, size_t& pos, uint32_t file_id, uint32_t base_offset,
                         uint32_t include_depth, uint32_t macro_depth, uint32_t exp_file,
                         uint32_t exp_line, SourceLoc macro_def_loc, std::vector<Token>& out);
  Status ParseDefine(std::string_view text, size_t& pos, SourceLoc loc);
  Status ParseTimescale(std::string_view text, size_t& pos, SourceLoc loc);
  Result<std::string> SubstituteMacro(const MacroDef& def, const std::vector<std::string>& args,
                                      SourceLoc call_loc) const;

  SourceManager& sources_;
  PreprocessOptions options_;
  std::unordered_map<std::string, MacroDef> macros_;
  std::vector<CondFrame> cond_stack_;
  Timescale timescale_{};
  std::string default_nettype_ = "wire";
  uint32_t current_expansion_id_ = 0;
  std::vector<std::string> active_macros_;
  std::vector<bool> legacy_verilog_kw_stack_;  ///< IEEE §22.14 `begin_keywords "1364-*"` stack.
  uint64_t macro_expansion_count_ = 0;
  bool macro_limit_reported_ = false;
};

}  // namespace svpp::lang
