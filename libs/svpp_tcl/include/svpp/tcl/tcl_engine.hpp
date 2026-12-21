// =============================================================================
// svpp/tcl/tcl_engine.hpp — Optional Embedded Tcl Simulation Control Leaf
// =============================================================================
//
// HOW THIS MODULE WORKS
// ---------------------
// Optional leaf adapter (`SVPP_ENABLE_TCL=AUTO|ON|OFF`) embedding a standard
// Tcl interpreter (`libtcl` 8.6 or 9.x) on top of
// `svpp::control::SimController` and `svpp::control::WaveDumpManager`.
//
// Architectural invariants:
//   - Core `svpp_base`, `svpp_ir`, `svpp_sim`, `svpp_wavedb`, `svpp_control`,
//     and `svpp_mcp` contain ZERO `tcl.h` headers.
//   - Uses `Tcl_CreateObjCommand2` (Tcl 9+) / `Tcl_CreateObjCommand` (Tcl 8.x)
//     with shared-pointer command slots so self-deleting or re-registered Tcl
//     commands cannot trigger use-after-free.
//   - Watchpoint condition expressions are NEVER evaluated inside
//     `Kernel::Run()` and NEVER capture raw `Tcl_Interp*` inside kernel
//     debugger predicates; complex Tcl expressions evaluate outside
//     `Kernel::Run()` via `SimController`'s `StopConditionCallback` using
//     `Tcl_EvalObjv` on `::expr`.
//   - Optional `safe_interp` mode creates a restricted safe child Tcl
//     interpreter (`Tcl_CreateChild(..., 1)` on Tcl 9+, `Tcl_CreateSlave(..., 1)`
//     on Tcl 8.x), blocks `::svpp::*` filesystem I/O commands, and enforces
//     recursion and command-count limits.
//   - Registers canonical `::svpp::*` C++ commands plus flavor-partitioned
//     embedded Tcl compatibility shims for interactive and batch scripts.
// =============================================================================

/// @file tcl_engine.hpp
/// @brief Optional embedded Tcl simulation-control engine (`svpp::tcl::TclEngine`).

#pragma once

#include <cstdint>
#include <filesystem>
#include <iosfwd>
#include <memory>
#include <string>
#include <string_view>

#include "svpp/base/error.hpp"
#include "svpp/control/sim_controller.hpp"

/// @brief Embedded Tcl scripting engine for simulation control and debug automation.
namespace svpp::tcl {

/// @brief Command alias flavor loaded into a `TclEngine` interpreter.
enum class TclFlavor : uint8_t {
  /// Loads core shims plus all non-conflicting compatibility dialect shims (`ucli`, `probe`, `do`).
  kAuto = 0,
  /// Canonical `::svpp::*` commands and minimal top-level core shims only (`run`, `step`, `stop`,
  /// `now`, `sim_time`, `get`, `force`, `deposit`, `release`, `forces`, `scope`, `find`,
  /// `describe`, `drivers`, `loads`, `stack`, `profile`, `database`, `probe`, `save`, `restore`,
  /// `coverage`, `power`, `sdf_annotate`, `test_plusarg`, `quit`, `finish`, `exit`).
  kSvpp = 1,
  /// Unified command-line interface dialect (core shims plus `dump`, `senv`, `show`, `env`,
  /// `readers`, `where`, `checkpoint`, `call`).
  kUcli = 2,
  /// Database/probe dialect (core shims plus `value` and `reset` aliases).
  kProbe = 3,
  /// Batch `do`-script dialect (core shims plus `do`, `examine`, `noforce`, `bp`, `bd`, `be`,
  /// `nobp`, `when`, `nowhen`, `vcd`, `restart`).
  kDo = 4,
};

/// @brief Returns the canonical lowercase string name of a `TclFlavor`.
/// @param flavor Dialect flavor enumerator.
/// @return Canonical flavor string (`"auto"`, `"svpp"`, `"ucli"`, `"probe"`, or `"do"`).
[[nodiscard]] std::string_view TclFlavorName(TclFlavor flavor) noexcept;

/// @brief Parses a CLI `--tcl-flavor` string into a `TclFlavor`.
/// @param raw Case-insensitive flavor name.
/// @return Parsed `TclFlavor`, or `ErrorCode::kInvalidOption` if unrecognized.
[[nodiscard]] Result<TclFlavor> ParseTclFlavor(std::string_view raw);

/// @brief Runtime configuration for `TclEngine`.
struct TclOptions {
  TclFlavor flavor = TclFlavor::kAuto;  ///< Top-level command compatibility flavor.
  bool safe_interp = false;             ///< True to create a restricted safe Tcl interpreter with
                                        ///< OS commands and `::svpp::*` host file I/O disabled
                                        ///< and recursion/command limits enforced.
  int safe_recursion_limit = 256;       ///< Maximum Tcl recursion depth when `safe_interp` is true
                                        ///< (clamped to a minimum of `16`).
  int safe_command_limit = 1'000'000;   ///< Maximum Tcl command count per eval when `safe_interp`
                                        ///< is true (`<= 0` disables the command-count limit).
  int safe_timeout_ms = 2'000;          ///< Maximum wall-clock milliseconds per eval when
                                        ///< `safe_interp` is true (`<= 0` disables time limit).
  std::ostream* out = nullptr;          ///< Optional stdout sink (defaults to `std::cout`).
  std::ostream* err = nullptr;          ///< Optional stderr sink (defaults to `std::cerr`).
};

/// @brief Embedded Tcl interpreter bound to a `svpp::control::SimController`.
class TclEngine {
 public:
  /// @brief Creates and initializes a Tcl interpreter bound to @p controller.
  /// @param controller Live simulation controller (must outlive this `TclEngine`).
  /// @param options Interpreter flavor, sandbox, execution limits, and stream options.
  /// @return Initialized `TclEngine`, or an error if Tcl initialization fails.
  [[nodiscard]] static Result<std::unique_ptr<TclEngine>> Create(control::SimController& controller,
                                                                 TclOptions options = {});

  /// @brief Destroys the owned Tcl interpreter via RAII and clears Tcl-owned stop actions.
  ~TclEngine();

  /// @brief Deleted copy constructor.
  TclEngine(const TclEngine&) = delete;

  /// @brief Deleted copy assignment operator.
  TclEngine& operator=(const TclEngine&) = delete;

  /// @brief Evaluates an in-memory Tcl script string (NUL-safe via `Tcl_EvalEx`).
  /// @param script Tcl source text to evaluate.
  /// @return Interpreter string result on success, or an error with line/stack details.
  [[nodiscard]] Result<std::string> EvalString(std::string_view script);

  /// @brief Reads and evaluates a `.tcl` / `.do` regular script file from disk.
  /// @param path Filesystem path to the script file.
  /// @return Interpreter string result on success, or an I/O / script error.
  [[nodiscard]] Result<std::string> EvalFile(const std::filesystem::path& path);

  /// @brief Runs an interactive multi-line Tcl REPL over @p in and @p out until EOF or quit.
  /// @param in Input stream supplying Tcl commands.
  /// @param out Output stream receiving prompts and results (diagnostics route to stderr when
  ///            @p out is `std::cout`, or to @p out otherwise).
  /// @return Requested process exit code (`0` on normal exit).
  int RunInteractiveLoop(std::istream& in, std::ostream& out);

  /// @brief Returns true if a script executed `quit`, `exit`, or `finish`.
  /// @return True when script termination was requested.
  [[nodiscard]] bool QuitRequested() const noexcept;

  /// @brief Returns the exit code passed to `quit`, `exit`, or `finish` (default `0`, or non-zero
  ///        if closing open waveform databases failed during termination).
  /// @return Requested integer exit code.
  [[nodiscard]] int ExitCode() const noexcept;

  /// @brief Returns the active `TclFlavor` configured for this interpreter.
  /// @return Active `TclFlavor`.
  [[nodiscard]] TclFlavor Flavor() const noexcept;

 private:
  struct Impl;
  explicit TclEngine(std::unique_ptr<Impl> impl);
  std::unique_ptr<Impl> impl_;
};

}  // namespace svpp::tcl
