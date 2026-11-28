// =============================================================================
// svpp/lang/source.hpp — Source File Table & O(log N) Line/Column Index
// =============================================================================
//
// HOW THIS MODULE WORKS
// ---------------------
// Every token, AST node, elaborated signal, and runtime `WaveDb` event carries
// a compact `svpp::SourceLoc` whose `file` field is a 1-based index into
// `SourceManager` (`0` = unknown/synthetic).
//
// When a file is registered (`AddBuffer` or `LoadFile`), `SourceManager` scans
// its newlines once to build a sorted `line_offsets` vector:
//
//   line_offsets[0] = 0          (byte offset of line 1, col 1)
//   line_offsets[1] = 24         (byte offset of line 2, col 1)
//   ...
//
// Converting any byte offset into `(line, column)` then takes O(log L) via
// `std::upper_bound`, without storing line/col per byte during lexing.
// =============================================================================

#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "svpp/base/diagnostic.hpp"
#include "svpp/base/error.hpp"

namespace svpp::lang {

/// Immutable source file buffer owned by `SourceManager`.
struct SourceFile {
  uint32_t id = 0;  ///< 1-based file ID (`0` is reserved for unknown).
  std::string path;
  std::string content;
  std::vector<uint32_t> line_offsets;  ///< Sorted byte offsets where each 1-based line begins.
};

/// Single preprocessor macro expansion frame stored in `SourceManager` for backtraces.
struct MacroExpansionRecord {
  std::string macro_name;
  SourceLoc call_loc = SourceLoc::Unknown();
  SourceLoc def_loc = SourceLoc::Unknown();
  uint32_t parent_id = 0;  ///< 1-based parent expansion ID (`0` = top-level call).
  uint32_t top_file = 0;   ///< Outermost file ID where expansion began.
  uint32_t top_line = 0;   ///< Outermost 1-based line where expansion began.
};

/// Owns all loaded SystemVerilog source buffers and resolves `` `include `` paths.
class SourceManager {
 public:
  SourceManager() = default;

  /// Adds an include search directory (`+incdir+` / `-I`).
  void AddIncludeDir(std::filesystem::path dir);

  /// Registers an in-memory source buffer and returns its 1-based file ID.
  [[nodiscard]] uint32_t AddBuffer(std::string virtual_path, std::string content);

  /// Reads a file from disk, registers it, and returns its 1-based file ID.
  [[nodiscard]] Result<uint32_t> LoadFile(const std::filesystem::path& path);

  /// Resolves an `` `include `` filename relative to `including_file` or include dirs.
  [[nodiscard]] Result<uint32_t> LoadInclude(std::string_view include_name, uint32_t including_file,
                                             SourceLoc directive_loc);

  /// Returns the `SourceFile` for a 1-based file ID, or `nullptr` if invalid.
  [[nodiscard]] const SourceFile* GetFile(uint32_t file_id) const noexcept;

  /// Returns all registered files in 1-based registration order.
  [[nodiscard]] const std::vector<SourceFile>& Files() const noexcept { return files_; }

  /// Converts `(file_id, byte_offset)` into a 1-based `(line, column)` `SourceLoc`.
  [[nodiscard]] SourceLoc LookupLoc(uint32_t file_id, uint32_t byte_offset,
                                    uint32_t expansion_file = 0,
                                    uint32_t expansion_line = 0) const noexcept;

  /// Extracts the 1-based source line text (without trailing `\r`/`\n`) for diagnostics.
  [[nodiscard]] std::string_view LineText(uint32_t file_id, uint32_t line) const noexcept;

  /// Formats `loc` as `"path:line:col"` (plus macro expansion chain if present).
  [[nodiscard]] std::string FormatLoc(SourceLoc loc) const;

  /// Records a macro expansion step and returns its 1-based expansion ID.
  [[nodiscard]] uint32_t AddMacroExpansion(std::string macro_name, SourceLoc call_loc,
                                           SourceLoc def_loc, uint32_t parent_id = 0);

  /// Returns the ordered macro expansion stack (innermost -> outermost) for `expansion_id`.
  [[nodiscard]] std::vector<MacroExpansionFrame> GetMacroStack(uint32_t expansion_id) const;

  /// Returns the macro expansion stack associated with `loc` (best match when no `expansion_id`).
  [[nodiscard]] std::vector<MacroExpansionFrame> GetMacroStackForLoc(SourceLoc loc) const;

  /// Constructs a `DiagnosticSpan` with resolved file path for `loc`.
  [[nodiscard]] DiagnosticSpan MakeSpan(SourceLoc loc, uint32_t length = 1,
                                        std::string label = {}) const;

  /// Populates resolved path and macro-expansion backtrace notes on `diag`.
  void EnrichDiagnostic(Diagnostic& diag, SourceLoc loc, uint32_t expansion_id = 0) const;

  /// Builds a non-owning `SourceLookup` backed by this `SourceManager` for diagnostic renderers.
  [[nodiscard]] SourceLookup MakeSourceLookup() const;

 private:
  static std::vector<uint32_t> BuildLineOffsets(std::string_view text);

  std::vector<SourceFile> files_;
  std::vector<std::filesystem::path> include_dirs_;
  std::vector<MacroExpansionRecord> expansions_;
};

}  // namespace svpp::lang
