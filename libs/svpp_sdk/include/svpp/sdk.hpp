// =============================================================================
// svpp/sdk.hpp — Frozen v1 Public C++23 Embedder SDK Facade (`svpp::v1`)
// =============================================================================
//
// STABILITY CONTRACT
// ------------------
// This header is the frozen, semver-governed C++23 public API for embedding
// `sv++` into custom EDA flows, test harnesses, and verification tools.
//
// Design guarantees:
//   - Zero AST / IR / Kernel header leakage: only standard C++23 headers are
//     included here; all compiler/simulator internals are hidden behind PIMPL.
//   - No exceptions, no RTTI (`-fno-exceptions -fno-rtti` safe).
//   - Additive-only evolution within `SVPP_SDK_API_VERSION_MAJOR == 1`.
//   - All evidence queries return deterministic, bounded `svpp.evidence/1` JSON.
// =============================================================================

#pragma once

#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace svpp::v1 {

/// Frozen v1 C++23 SDK major version constant (additive-only within major v1).
inline constexpr uint32_t kApiVersionMajor = 1u;

/// Frozen v1 C++23 SDK minor version constant.
inline constexpr uint32_t kApiVersionMinor = 0u;

/// Semantic version tuple of the linked `svpp::sdk` library.
struct ApiVersion {
  uint32_t major = kApiVersionMajor;
  uint32_t minor = kApiVersionMinor;
  std::string product_version;
};

/// Returns the version of the linked `svpp` runtime.
[[nodiscard]] ApiVersion GetApiVersion();

/// Compilation & elaboration options for `Session::CompileString` / `Session::CompileFiles`.
struct CompileOptions {
  std::vector<std::filesystem::path> include_dirs;
  std::unordered_map<std::string, std::string> defines;
  std::optional<std::string> top_module;
  std::unordered_map<std::string, std::string> param_overrides;
  bool allow_no_modules = false;
};

/// Execution options for `Session::Run`.
struct RunOptions {
  bool parallel = false;              ///< `true` enables Taskflow multi-core evaluation.
  uint32_t threads = 4;               ///< Worker count when `parallel == true`.
  std::optional<uint64_t> max_time;   ///< Optional simulation end-time cap.
  bool strict_time_limit = false;     ///< Report error if `max_time` is reached before `$finish`.
  bool record_waves = true;           ///< Record transitions in `WaveDb` for evidence queries.
  uint64_t max_wave_mb = 0;           ///< Optional `WaveDb` memory cap in MiB (`0` = unlimited).
  std::vector<std::string> plusargs;  ///< Runtime `+ARG[=VAL]` plusargs.
  std::optional<std::filesystem::path> vcd_path;
  std::string xprop_mode = "off";          ///< `"off"`, `"tmerge"`, or `"xmerge"`.
  bool xprop_clock_edges = true;           ///< Merge ambiguous clock/reset edges under X-prop.
  bool xprop_warn_two_state = false;       ///< Warn & count 4-state X/Z -> 2-state truncation.
  std::vector<std::string> xprop_scopes;   ///< Optional instance path include globs.
  std::vector<std::string> xprop_modules;  ///< Optional module name include globs.
  std::vector<std::string> xprop_exclude;  ///< Optional scope/module exclude globs.
};

/// Summary returned by `Session::CompileString` / `Session::CompileFiles`.
struct CompileSummary {
  bool ok = false;
  uint32_t error_count = 0;
  uint32_t warning_count = 0;
  std::string diagnostics_json;  ///< `svpp.diagnostics/1` JSON payload.
  std::string first_error;       ///< Human-readable first error (empty when `ok == true`).
};

/// Summary returned by `Session::Run`.
struct RunSummary {
  bool ok = false;
  uint64_t end_time = 0;
  uint64_t delta_count = 0;
  bool finished = false;
  bool hit_time_limit = false;
  std::string stdout_text;
  std::string error_message;
};

/// Single-signal 4-state snapshot read from a live or completed `Session`.
struct SignalSnapshot {
  std::string path;
  uint32_t width = 0;
  bool is_signed = false;
  std::string value;  ///< Canonical SV literal (e.g. `8'h5a`, `4'b10x1`).
  bool has_x = false;
  bool has_z = false;
};

/// High-level, PIMPL-isolated IEEE 1800-2023 simulation & evidence session (`svpp::v1`).
class Session {
 public:
  Session();
  ~Session();

  Session(const Session&) = delete;
  Session& operator=(const Session&) = delete;
  Session(Session&&) noexcept;
  Session& operator=(Session&&) noexcept;

  /// Compiles and lowers an in-memory SystemVerilog source string into this session.
  [[nodiscard]] CompileSummary CompileString(std::string virtual_path, std::string content,
                                             const CompileOptions& options = {});

  /// Compiles and lowers one or more SystemVerilog source files on disk into this session.
  [[nodiscard]] CompileSummary CompileFiles(const std::vector<std::filesystem::path>& files,
                                            const CompileOptions& options = {});

  /// Returns true if a compiled design is loaded in this session.
  [[nodiscard]] bool HasDesign() const noexcept;

  /// Executes the compiled design and populates the in-memory `WaveDb` (when `record_waves`).
  [[nodiscard]] RunSummary Run(const RunOptions& options = {});

  /// Returns all hierarchical signal paths in the compiled design.
  [[nodiscard]] std::vector<std::string> SignalPaths() const;

  /// Reads the current settled 4-state value of `signal_path` from the simulation state.
  [[nodiscard]] std::optional<SignalSnapshot> ReadSignal(std::string_view signal_path) const;

  /// Returns a bounded `svpp.evidence/1` JSON snapshot of signals matching `glob_pattern` at
  /// `time`.
  [[nodiscard]] std::string InspectStateJson(uint64_t time, std::string_view glob_pattern = "*",
                                             size_t max_signals = 64,
                                             size_t budget_bytes = 65536) const;

  /// Returns a bounded `svpp.evidence/1` JSON backward active driver cone for `signal_path` at
  /// `time`.
  [[nodiscard]] std::string ActiveDriverConeJson(std::string_view signal_path, uint64_t time,
                                                 uint32_t max_depth = 4,
                                                 size_t budget_bytes = 65536) const;

  /// Returns a bounded `svpp.evidence/1` JSON causal X-origin chain for `signal_path` at `time`.
  [[nodiscard]] std::string FindXOriginJson(std::string_view signal_path, uint64_t time,
                                            uint32_t max_depth = 6,
                                            size_t budget_bytes = 65536) const;

  /// Writes the recorded waveform database to IEEE 1364 VCD format; returns empty string on success
  /// or an error message on failure.
  [[nodiscard]] std::string WriteVcd(const std::filesystem::path& path) const;

  /// Writes the recorded waveform database to compressed binary FST format; returns empty string on
  /// success or an error message on failure.
  [[nodiscard]] std::string WriteFst(const std::filesystem::path& path) const;

  /// Compares two waveform files (`.vcd` or `.fst`) and returns `svpp.evidence/1` `diff_traces`
  /// JSON, or an error JSON object if loading fails.
  [[nodiscard]] static std::string DiffTraceFilesJson(const std::filesystem::path& lhs_path,
                                                      const std::filesystem::path& rhs_path,
                                                      std::string_view glob_pattern = "*",
                                                      size_t max_diffs = 32);

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace svpp::v1
