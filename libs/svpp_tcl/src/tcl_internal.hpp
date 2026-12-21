/// @file tcl_internal.hpp
/// @brief Private Tcl 8.6 / 9.x C API bridge, RAII interpreter guard, UAF-safe
///        command registration slots, and internal registration helpers (`libs/svpp_tcl`).

#pragma once

#include <tcl.h>

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <iostream>
#include <limits>
#include <memory>
#include <ostream>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "svpp/control/sim_controller.hpp"
#include "svpp/tcl/tcl_engine.hpp"

namespace svpp::tcl::detail {

#if defined(TCL_MAJOR_VERSION) && (TCL_MAJOR_VERSION >= 9)
using SvppTclSize = Tcl_Size;
#else
using SvppTclSize = int;
#endif

/// RAII owner for `Tcl_Interp*` (and optional parent interpreter for safe-mode child sandboxing)
/// guaranteeing zero leaks.
struct InterpGuard {
  Tcl_Interp* parent = nullptr;
  Tcl_Interp* interp = nullptr;

  InterpGuard() = default;
  explicit InterpGuard(Tcl_Interp* p, Tcl_Interp* parent_p = nullptr) noexcept
      : parent(parent_p), interp(p) {}

  ~InterpGuard() { Reset(); }

  void Reset() noexcept {
    if (parent != nullptr) {
      Tcl_DeleteInterp(parent);
    } else if (interp != nullptr) {
      Tcl_DeleteInterp(interp);
    }
    parent = nullptr;
    interp = nullptr;
  }

  InterpGuard(const InterpGuard&) = delete;
  InterpGuard& operator=(const InterpGuard&) = delete;
  InterpGuard(InterpGuard&& other) noexcept : parent(other.parent), interp(other.interp) {
    other.parent = nullptr;
    other.interp = nullptr;
  }
  InterpGuard& operator=(InterpGuard&& other) noexcept {
    if (this != &other) {
      Reset();
      parent = other.parent;
      interp = other.interp;
      other.parent = nullptr;
      other.interp = nullptr;
    }
    return *this;
  }
};

/// RAII `Tcl_Preserve` / `Tcl_Release` guard keeping `interp` alive across nested evaluation.
struct ScopedTclPreserve {
  Tcl_Interp* interp = nullptr;

  explicit ScopedTclPreserve(Tcl_Interp* ip) noexcept : interp(ip) {
    if (interp != nullptr) {
      Tcl_Preserve(interp);
    }
  }
  ~ScopedTclPreserve() {
    if (interp != nullptr) {
      Tcl_Release(interp);
    }
  }
  ScopedTclPreserve(const ScopedTclPreserve&) = delete;
  ScopedTclPreserve& operator=(const ScopedTclPreserve&) = delete;
};

/// Shared command handler signature accepting Tcl object arguments.
using TclObjHandler = std::function<int(Tcl_Interp*, const std::vector<std::string_view>& args)>;

/// Reference-counted slot preventing UAF if a Tcl command deletes or renames itself mid-call.
struct CommandSlot {
  TclObjHandler handler;
};

/// Holder passed as client data to `Tcl_CreateObjCommand*`; holds one strong ref released by Tcl.
struct CommandClientData {
  std::shared_ptr<CommandSlot> slot;
};

/// Extracts a `std::string_view` from a `Tcl_Obj*` across both Tcl 8.x and Tcl 9.x.
inline std::string_view ObjToView(Tcl_Obj* obj) noexcept {
  if (obj == nullptr) {
    return {};
  }
  SvppTclSize len = 0;
  const char* ptr = Tcl_GetStringFromObj(obj, &len);
  if (ptr == nullptr || len <= 0) {
    return {};
  }
  return {ptr, static_cast<size_t>(len)};
}

/// Sets the Tcl interpreter result to UTF-8 string @p text with length bounds clamping.
inline void SetResultStr(Tcl_Interp* interp, std::string_view text) {
  constexpr auto kMaxLen = static_cast<size_t>(std::numeric_limits<SvppTclSize>::max());
  const size_t clamped = std::min(text.size(), kMaxLen);
  Tcl_SetObjResult(interp, Tcl_NewStringObj(clamped == 0u ? "" : text.data(),
                                            static_cast<SvppTclSize>(clamped)));
}

/// Sets the Tcl interpreter result to a Tcl list of strings with checked append and refcount
/// hygiene.
inline void SetResultList(Tcl_Interp* interp, const std::vector<std::string>& items) {
  constexpr auto kMaxLen = static_cast<size_t>(std::numeric_limits<SvppTclSize>::max());
  Tcl_Obj* list_obj = Tcl_NewListObj(0, nullptr);
  Tcl_IncrRefCount(list_obj);
  for (const std::string& item : items) {
    const size_t clamped = std::min(item.size(), kMaxLen);
    Tcl_Obj* elem =
        Tcl_NewStringObj(clamped == 0u ? "" : item.data(), static_cast<SvppTclSize>(clamped));
    if (Tcl_ListObjAppendElement(interp, list_obj, elem) != TCL_OK) {
      Tcl_IncrRefCount(elem);
      Tcl_DecrRefCount(elem);
      Tcl_DecrRefCount(list_obj);
      return;
    }
  }
  Tcl_SetObjResult(interp, list_obj);
  Tcl_DecrRefCount(list_obj);
}

/// Formats an `svpp::Error` as a Tcl error result and returns `TCL_ERROR`.
inline int ReturnTclError(Tcl_Interp* interp, const Error& err) {
  SetResultStr(interp, err.Format());
  return TCL_ERROR;
}

/// Formats a plain error message as a Tcl error result and returns `TCL_ERROR`.
inline int ReturnTclErrorMsg(Tcl_Interp* interp, std::string_view msg) {
  SetResultStr(interp, msg);
  return TCL_ERROR;
}

/// Registers a UAF-safe Tcl object command backed by a `shared_ptr<CommandSlot>`.
void RegisterObjCommand(Tcl_Interp* interp, const char* name, TclObjHandler handler);

/// Shared runtime state owned by `TclEngine::Impl`.
struct EngineState {
  control::SimController& ctrl;
  TclOptions opts;
  InterpGuard guard;
  bool quit_requested = false;
  int exit_code = 0;
  std::vector<uint32_t> owned_stop_action_ids;
  std::unordered_map<uint32_t, std::vector<uint32_t>> linked_breakpoints;

  EngineState(control::SimController& c, TclOptions o) : ctrl(c), opts(o) {}

  ~EngineState() {
    for (const uint32_t bp_id : owned_stop_action_ids) {
      ctrl.ClearStopAction(bp_id);
    }
  }

  EngineState(const EngineState&) = delete;
  EngineState& operator=(const EngineState&) = delete;

  [[nodiscard]] std::ostream& Out() const noexcept {
    return opts.out != nullptr ? *opts.out : std::cout;
  }
  [[nodiscard]] std::ostream& Err() const noexcept {
    return opts.err != nullptr ? *opts.err : std::cerr;
  }
};

/// Registers core simulation/inspection `::svpp::*` C++ commands on `state.guard.interp`.
void RegisterCanonicalCommands(EngineState& state);

/// Registers breakpoint/watchpoint `::svpp::stop` command on `state.guard.interp`.
void RegisterDebugCommands(EngineState& state);

/// Registers waveform database/probe, checkpoint, coverage, power, SDF, and plusarg
/// `::svpp::*` C++ commands on `state.guard.interp`.
void RegisterWaveAndSubsystemCommands(EngineState& state);

/// Strict unsigned 64-bit decimal integer parser (rejects NUL, signs, and trailing garbage).
[[nodiscard]] bool ParseU64Strict(std::string_view raw, uint64_t& out);

/// Strict signed 64-bit decimal integer parser (rejects NUL, leading `+`, and trailing garbage).
[[nodiscard]] bool ParseI64Strict(std::string_view raw, int64_t& out);

/// Strict unsigned 32-bit decimal integer parser rejecting values `> UINT32_MAX`.
[[nodiscard]] bool ParseU32Strict(std::string_view raw, uint32_t& out);

/// Strict finite floating-point parser (rejects NUL, leading `+`, NaN/Inf, and trailing garbage).
[[nodiscard]] bool ParseDoubleStrict(std::string_view raw, double& out);

/// Parses a single-token (`10ns`, `100`) or two-token (`10 ns`) simulation time starting at @p idx,
/// advancing @p idx past all consumed tokens.
[[nodiscard]] Result<uint64_t> ParseTimeTokens(const std::vector<std::string_view>& args,
                                               size_t& idx, ir::TimescaleInfo ts);

/// Validates @p raw_path against embedded NULs, `safe_interp`, and `SimController::ValidateIoPath`.
[[nodiscard]] Result<std::filesystem::path> CheckSafeFileIo(const EngineState& state,
                                                            std::string_view cmd,
                                                            std::string_view raw_path);

/// Triggers immediate Tcl evaluation unwinding (through `catch`) when quit/finish is requested.
int TriggerQuitUnwind(Tcl_Interp* interp);

/// Builds a non-re-entrant `StopActionCallback` for evaluating Tcl stop-action scripts.
[[nodiscard]] control::StopActionCallback MakeStopCallback(EngineState& state, Tcl_Interp* interp);

/// Builds a `StopConditionCallback` evaluating `StopAction::condition_expr` via
/// `Tcl_EvalObjv` on `::expr` outside `Kernel::Run()`.
[[nodiscard]] control::StopConditionCallback MakeStopConditionCallback(EngineState& state,
                                                                       Tcl_Interp* interp);

/// Loads embedded Tcl compatibility shims matching `state.opts.flavor`.
[[nodiscard]] Status InstallDialectShims(EngineState& state);

/// Evaluates @p script on @p interp with `Tcl_EvalEx` (NUL-safe) and returns its result or error.
[[nodiscard]] Result<std::string> EvalScriptOnInterp(EngineState& state, Tcl_Interp* interp,
                                                     std::string_view script, int eval_flags = 0,
                                                     bool refresh_limits = true);

}  // namespace svpp::tcl::detail
