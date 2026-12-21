/// @file sdk.hpp
/// @brief Frozen v1 Public C++23 Embedder SDK Facade (`svpp::v1`).
///
/// Stability contract:
///   - Zero AST / IR / Kernel header leakage: only standard C++23 headers are
///     included here; all compiler and simulator internals are hidden behind PIMPL.
///   - No exceptions, no RTTI (`-fno-exceptions -fno-rtti` safe).
///   - Additive-only evolution within `kApiVersionMajor == 1u`.
///   - All evidence queries return deterministic, bounded `svpp.evidence/1` JSON.

#pragma once

#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

/// Frozen v1 C++23 embedder SDK namespace.
namespace svpp::v1 {

/// Frozen v1 C++23 SDK major version constant (additive-only within major v1).
inline constexpr uint32_t kApiVersionMajor = 1u;

/// Frozen v1 C++23 SDK minor version constant.
inline constexpr uint32_t kApiVersionMinor = 0u;

/// Semantic version tuple of the linked `svpp::sdk` library.
struct ApiVersion {
  uint32_t major = kApiVersionMajor;  ///< SDK major API version.
  uint32_t minor = kApiVersionMinor;  ///< SDK minor API version.
  std::string product_version;        ///< Product release string (e.g. `"1.13.0"`).
};

/// Returns the version of the linked `svpp` runtime.
/// @return Semantic API and product version descriptor.
[[nodiscard]] ApiVersion GetApiVersion();

/// Compilation & elaboration options for `Session::CompileString` / `Session::CompileFiles`.
struct CompileOptions {
  std::vector<std::filesystem::path> include_dirs;  ///< Preprocessor include search paths.
  std::unordered_map<std::string, std::string>
      defines;                            ///< Initial preprocessor macro definitions.
  std::optional<std::string> top_module;  ///< Optional explicit top-level module name.
  std::unordered_map<std::string, std::string>
      param_overrides;            ///< Top-level parameter overrides (`name -> expr`).
  bool allow_no_modules = false;  ///< Allows package/unit-only compilation without a top module.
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
  std::optional<std::filesystem::path> vcd_path;  ///< Optional VCD output path written during run.
  std::string xprop_mode = "off";     ///< X-propagation mode: `"off"`, `"tmerge"`, or `"xmerge"`.
  bool xprop_clock_edges = true;      ///< Merge ambiguous clock/reset edges under X-prop.
  bool xprop_warn_two_state = false;  ///< Warn & count 4-state X/Z -> 2-state truncation.
  std::vector<std::string> xprop_scopes;   ///< Optional instance path include globs.
  std::vector<std::string> xprop_modules;  ///< Optional module name include globs.
  std::vector<std::string> xprop_exclude;  ///< Optional scope/module exclude globs.
};

/// Summary returned by `Session::CompileString` / `Session::CompileFiles`.
struct CompileSummary {
  bool ok = false;             ///< `true` if compilation and elaboration succeeded without errors.
  uint32_t error_count = 0;    ///< Number of error diagnostics emitted.
  uint32_t warning_count = 0;  ///< Number of warning diagnostics emitted.
  std::string diagnostics_json;  ///< `svpp.diagnostics/1` JSON payload.
  std::string first_error;       ///< Human-readable first error (empty when `ok == true`).
};

/// Summary returned by `Session::Run`.
struct RunSummary {
  bool ok = false;              ///< `true` if simulation completed without fatal runtime errors.
  uint64_t end_time = 0;        ///< Final simulation timestamp reached.
  uint64_t delta_count = 0;     ///< Total delta cycles executed.
  bool finished = false;        ///< `true` if simulation terminated via `$finish`.
  bool hit_time_limit = false;  ///< `true` if execution stopped due to `max_time`.
  std::string stdout_text;      ///< Captured `$display` / `$write` output text.
  std::string error_message;    ///< Error description when `ok == false`.
};

/// Single-signal 4-state snapshot read from a live or completed `Session`.
struct SignalSnapshot {
  std::string path;        ///< Hierarchical path of the signal.
  uint32_t width = 0;      ///< Bit width of the signal.
  bool is_signed = false;  ///< `true` if the signal has signed semantics.
  std::string value;       ///< Canonical SV literal (e.g. `8'h5a`, `4'b10x1`).
  bool has_x = false;      ///< `true` if any bit of `value` is X.
  bool has_z = false;      ///< `true` if any bit of `value` is Z.
};

/// High-level, PIMPL-isolated IEEE 1800-2023 simulation & evidence session (`svpp::v1`).
class Session {
 public:
  /// Constructs an empty simulation session.
  Session();

  /// Destroys the session and releases all internal design, kernel, and waveform state.
  ~Session();

  Session(const Session&) = delete;
  Session& operator=(const Session&) = delete;

  /// Move-constructs a session, transferring ownership of the underlying PIMPL state.
  /// @param other Source session to move from.
  Session(Session&& other) noexcept;

  /// Move-assigns a session, transferring ownership of the underlying PIMPL state.
  /// @param other Source session to move from.
  /// @return Reference to `*this`.
  Session& operator=(Session&& other) noexcept;

  /// Compiles and lowers an in-memory SystemVerilog source string into this session.
  /// @param virtual_path Logical source filename used in diagnostics.
  /// @param content SystemVerilog source text.
  /// @param options Compilation and elaboration options.
  /// @return `CompileSummary` with status and serialized diagnostics.
  [[nodiscard]] CompileSummary CompileString(std::string virtual_path, std::string content,
                                             const CompileOptions& options = {});

  /// Compiles and lowers one or more SystemVerilog source files on disk into this session.
  /// @param files Ordered list of SystemVerilog source file paths.
  /// @param options Compilation and elaboration options.
  /// @return `CompileSummary` with status and serialized diagnostics.
  [[nodiscard]] CompileSummary CompileFiles(const std::vector<std::filesystem::path>& files,
                                            const CompileOptions& options = {});

  /// Returns true if a compiled design is loaded in this session.
  /// @return `true` when a valid compiled design is loaded.
  [[nodiscard]] bool HasDesign() const noexcept;

  /// Executes the compiled design and populates the in-memory `WaveDb` (when `record_waves`).
  /// @param options Execution, X-propagation, plusarg, and waveform options.
  /// @return `RunSummary` containing status, timing metrics, stdout, or error message.
  [[nodiscard]] RunSummary Run(const RunOptions& options = {});

  /// Returns all hierarchical signal paths in the compiled design.
  /// @return Vector of hierarchical signal paths (empty if no design is loaded).
  [[nodiscard]] std::vector<std::string> SignalPaths() const;

  /// Reads the current settled 4-state value of `signal_path` from the simulation state.
  /// @param signal_path Hierarchical path of the signal to inspect.
  /// @return `SignalSnapshot` if the signal exists and a kernel state is available.
  [[nodiscard]] std::optional<SignalSnapshot> ReadSignal(std::string_view signal_path) const;

  /// Returns a bounded `svpp.evidence/1` JSON snapshot of signals matching `glob_pattern` at
  /// `time`.
  /// @param time Simulation timestamp to inspect.
  /// @param glob_pattern Wildcard filter over hierarchical signal paths.
  /// @param max_signals Maximum number of matching signals to include.
  /// @param budget_bytes Maximum serialized JSON byte budget.
  /// @return Bounded `svpp.evidence/1` JSON string (or `"{}"` if no waveform DB exists).
  [[nodiscard]] std::string InspectStateJson(uint64_t time, std::string_view glob_pattern = "*",
                                             size_t max_signals = 64,
                                             size_t budget_bytes = 65536) const;

  /// Returns a bounded `svpp.evidence/1` JSON backward active driver cone for `signal_path` at
  /// `time`.
  /// @param signal_path Target hierarchical signal path.
  /// @param time Simulation timestamp for the backward cone trace.
  /// @param max_depth Maximum backward driver traversal depth.
  /// @param budget_bytes Maximum serialized JSON byte budget.
  /// @return Bounded `svpp.evidence/1` JSON string (or `"{}"` if no waveform DB exists).
  [[nodiscard]] std::string ActiveDriverConeJson(std::string_view signal_path, uint64_t time,
                                                 uint32_t max_depth = 4,
                                                 size_t budget_bytes = 65536) const;

  /// Returns a bounded `svpp.evidence/1` JSON causal X-origin chain for `signal_path` at `time`.
  /// @param signal_path Target hierarchical signal path.
  /// @param time Simulation timestamp where X is observed.
  /// @param max_depth Maximum backward causal traversal depth.
  /// @param budget_bytes Maximum serialized JSON byte budget.
  /// @return Bounded `svpp.evidence/1` JSON string (or `"{}"` if no waveform DB exists).
  [[nodiscard]] std::string FindXOriginJson(std::string_view signal_path, uint64_t time,
                                            uint32_t max_depth = 6,
                                            size_t budget_bytes = 65536) const;

  /// Writes the recorded waveform database to IEEE 1364 VCD format.
  /// @param path Destination VCD file path.
  /// @return Empty string on success, or a human-readable error message on failure.
  [[nodiscard]] std::string WriteVcd(const std::filesystem::path& path) const;

  /// Writes the recorded waveform database to compressed binary FST format.
  /// @param path Destination FST file path.
  /// @return Empty string on success, or a human-readable error message on failure.
  [[nodiscard]] std::string WriteFst(const std::filesystem::path& path) const;

  /// Compares two waveform files (`.vcd` or `.fst`) and returns `svpp.evidence/1` `diff_traces`
  /// JSON, or an error JSON object if loading fails.
  /// @param lhs_path Baseline waveform file path.
  /// @param rhs_path Candidate waveform file path.
  /// @param glob_pattern Wildcard filter over hierarchical signal paths.
  /// @param max_diffs Maximum number of divergence entries to include.
  /// @return JSON string containing the diff packet or an escaped `{"error":"..."}` object.
  [[nodiscard]] static std::string DiffTraceFilesJson(const std::filesystem::path& lhs_path,
                                                      const std::filesystem::path& rhs_path,
                                                      std::string_view glob_pattern = "*",
                                                      size_t max_diffs = 32);

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace svpp::v1
