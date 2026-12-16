// =============================================================================
// studio_source_index.hpp — Lightweight SystemVerilog Source Indexer & Code Tracer
// =============================================================================
//
// Indexes attached SystemVerilog/Verilog sources (`.sv`, `.svh`, `.v`, `.vh`,
// `.f` filelists, or project directories) to provide:
//   - Code browser outline (`svpp.source_outline/1`) of files, modules,
//     interfaces, packages, classes, and signal declarations
//   - Hierarchy scope-to-unit binding against loaded `WaveDb` scopes
//   - Static driver / load / port-connection / virtual-interface attribution
//     bound directly into `WaveDb` (`AddStaticProcessMeta`) without touching
//     `.fst`/`.vcd` transitions
//   - In-code symbol tracing (`svpp.code_trace/1`) for Drivers, Loads (Fan-Out),
//     and Go-to-Declaration from both `svSource` and `svWave`
// =============================================================================

#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "svpp/base/error.hpp"
#include "svpp/wavedb/wavedb.hpp"

namespace svpp::studio {

struct IndexedSignalDecl {
  std::string name;
  std::string direction;  ///< "input" | "output" | "inout" | "internal" | "param"
  uint32_t line = 0;
  std::string snippet;
};

struct IndexedPortConn {
  std::string port_name;
  std::string actual_expr;
  uint32_t line = 0;
  std::string snippet;
};

struct IndexedInstantiation {
  std::string target_unit;
  std::string inst_name;
  uint32_t line = 0;
  std::vector<IndexedPortConn> ports;
};

struct IndexedWriteSite {
  std::string lhs_base;    ///< Signal name (or interface var when `lhs_member` non-empty)
  std::string lhs_member;  ///< Non-empty for `u_if.sig` or `vif.sig`
  std::string process_kind;
  uint32_t line = 0;
  std::string snippet;
  std::vector<std::string> rhs_tokens;
};

struct IndexedReadSite {
  std::string target_base;    ///< Signal name being read (or interface var)
  std::string target_member;  ///< Non-empty for `u_if.sig` or `vif.sig`
  std::string write_target;   ///< Enclosing LHS target if inside an assignment
  std::string process_kind;
  uint32_t line = 0;
  std::string snippet;
};

struct IndexedUnit {
  std::string kind;  ///< "module" | "interface" | "package" | "class" | "program"
  std::string name;
  std::string file;
  uint32_t line = 0;
  uint32_t end_line = 0;
  std::vector<IndexedSignalDecl> signals;
  std::vector<IndexedInstantiation> instances;
  std::vector<std::pair<std::string, std::string>> vif_fields;  ///< (var_name, iface_type)
  std::vector<IndexedWriteSite> writes;
  std::vector<IndexedReadSite> reads;
};

struct IndexedFileInfo {
  std::string path;
  std::string name;
  std::string dir;
  uint32_t line_count = 0;
  std::vector<size_t> unit_indices;
};

struct ScopeBinding {
  std::string scope;
  size_t unit_index = 0;
};

struct CodeTraceHit {
  std::string kind;           ///< "driver" | "load" | "port_conn" | "declaration"
  std::string signal;         ///< Resolved queried signal path
  std::string target_signal;  ///< Affected / connected signal path
  std::string process_kind;   ///< "assign" | "always_ff" | "always_comb" | "port" | "task" | ...
  std::string file;
  uint32_t line = 0;
  std::string snippet;
  std::string value;
  uint64_t last_change_time = 0;
  bool has_x = false;
  bool has_z = false;
};

struct CodeTraceResult {
  std::string action;
  std::string symbol;
  std::string resolved_signal;
  std::string value_at_time;
  uint64_t query_time = 0;
  std::optional<CodeTraceHit> declaration;
  std::vector<CodeTraceHit> hits;
};

class SourceCodeIndex {
 public:
  /// Collects `.sv`/`.svh`/`.v`/`.vh` files from a directory, `.f`/`.flist`/`.vc` filelist,
  /// or single source file. Explicit filelists use CLI -F semantics. Directory discovery
  /// excludes generated trees and reports the first skipped path if a scan bound is reached.
  [[nodiscard]] static Result<std::vector<std::filesystem::path>> CollectFiles(
      const std::filesystem::path& path);

  /// Checks if `wave_path.parent_path()` contains SystemVerilog sources declaring any of
  /// `top_scopes` (used to auto-attach companion RTL when opening `.fst`/`.vcd` waveforms).
  [[nodiscard]] static std::optional<std::filesystem::path> DetectCompanionSourceDir(
      const std::filesystem::path& wave_path, const std::vector<std::string>& top_scopes);

  void Clear() noexcept;

  /// Rebuilds the symbol, hierarchy, driver, and load index from loaded source texts and scopes.
  void Build(const std::unordered_map<std::string, std::string>& source_texts,
             const wavedb::WaveDb& wavedb);

  /// Binds static driver/read provenance from this index into `wavedb` without modifying
  /// recorded waveform transitions. Returns the number of process metadata records attached.
  size_t BindToWaveDb(wavedb::WaveDb& wavedb) const;

  [[nodiscard]] bool Empty() const noexcept { return files_.empty(); }

  /// Resolves a bare identifier or hierarchical path at `(file_hint, line_hint)` to a full
  /// waveform signal path present in `wavedb` (if any).
  [[nodiscard]] std::string ResolveSignalPath(std::string_view signal_or_symbol,
                                              std::string_view file_hint, uint32_t line_hint,
                                              const wavedb::WaveDb& wavedb) const;

  /// Finds the RTL declaration (signal, port, or unit header) for a signal path or symbol.
  [[nodiscard]] std::optional<CodeTraceHit> FindDeclaration(std::string_view signal_or_symbol,
                                                            std::string_view file_hint = "",
                                                            uint32_t line_hint = 0) const;

  /// Returns the top-most bound module/interface location (for initial `svSource` focus).
  [[nodiscard]] std::optional<CodeTraceHit> PrimaryTopUnit() const;

  /// Executes `drivers`, `loads`, or `declaration` tracing for a waveform path or code symbol.
  [[nodiscard]] CodeTraceResult TraceSymbol(std::string_view action,
                                            std::string_view signal_or_symbol,
                                            std::string_view file_hint, uint32_t line_hint,
                                            const wavedb::WaveDb& wavedb,
                                            uint64_t query_time) const;

  /// Serializes `svpp.source_outline/1` for the `svSource` Code Browser sidebar.
  [[nodiscard]] std::string BuildOutlineJson(std::string_view attached_root) const;

  /// Serializes `svpp.code_trace/1` for the `svSource` trace hits strip.
  [[nodiscard]] static std::string SerializeTraceResultJson(const CodeTraceResult& res);

 private:
  void IndexSingleFile(const std::string& path, const std::string& text);
  void BuildScopeBindings(const wavedb::WaveDb& wavedb);
  [[nodiscard]] std::optional<size_t> FindUnitByName(std::string_view name) const;
  [[nodiscard]] std::optional<size_t> FindUnitAtLocation(std::string_view file,
                                                         uint32_t line) const;
  [[nodiscard]] std::vector<std::string> ScopesForUnit(size_t unit_idx) const;
  [[nodiscard]] std::string LookupPortDirection(std::string_view unit_name,
                                                std::string_view port_name) const;

  std::vector<IndexedFileInfo> files_;
  std::vector<IndexedUnit> units_;
  std::unordered_map<std::string, size_t> unit_by_name_;
  std::unordered_map<std::string, size_t> scope_to_unit_;
  std::unordered_map<size_t, std::vector<std::string>> unit_to_scopes_;
};

}  // namespace svpp::studio
