/// @file tcl_engine.cpp
/// @brief `TclEngine` lifecycle, RAII `Tcl_Interp*` ownership, UAF-safe command trampoline,
///        safe-interpreter sandboxing, script evaluation, and multi-line interactive REPL.

#include "svpp/tcl/tcl_engine.hpp"

#include <fmt/format.h>
#ifdef _WIN32
#include <io.h>

#include <cstdio>
#else
#include <unistd.h>
#endif

#include <algorithm>
#include <array>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <mutex>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "svpp/base/text_util.hpp"
#include "tcl_internal.hpp"

namespace svpp::tcl {

namespace detail {

namespace {

#if defined(TCL_MAJOR_VERSION) && (TCL_MAJOR_VERSION >= 9)
int ObjCmdTrampoline(void* client_data, Tcl_Interp* interp, Tcl_Size objc, Tcl_Obj* const* objv) {
#else
int ObjCmdTrampoline(ClientData client_data, Tcl_Interp* interp, int objc, Tcl_Obj* const* objv) {
#endif
  auto* holder = static_cast<CommandClientData*>(client_data);
  if (holder == nullptr || !holder->slot) {
    return ReturnTclErrorMsg(interp, "internal error: null Tcl command slot");
  }
  // Keep a local strong ref across invocation so `rename <cmd> ""` inside the
  // command body cannot destroy `slot` before the trampoline returns.
  std::shared_ptr<CommandSlot> keep_alive = holder->slot;
  std::vector<std::string_view> args;
  args.reserve(objc > 0 ? static_cast<size_t>(objc) : 0u);
  for (SvppTclSize i = 0; i < objc; ++i) {
    args.push_back(ObjToView(objv[i]));
  }
  return keep_alive->handler(interp, args);
}

#if defined(TCL_MAJOR_VERSION) && (TCL_MAJOR_VERSION >= 9)
void ObjCmdDeleteProc(void* client_data) {
#else
void ObjCmdDeleteProc(ClientData client_data) {
#endif
  auto* holder = static_cast<CommandClientData*>(client_data);
  delete holder;
}

void EnsureTclExecutableInitialized() {
  static std::once_flag kTclInitOnce;
  std::call_once(kTclInitOnce, []() { Tcl_FindExecutable(nullptr); });
}

}  // namespace

void RefreshSafeEvalLimits(const EngineState& state, Tcl_Interp* interp) {
  if (!state.opts.safe_interp || interp == nullptr) {
    return;
  }
#if defined(TCL_MAJOR_VERSION) && \
    ((TCL_MAJOR_VERSION > 8) || (TCL_MAJOR_VERSION == 8 && TCL_MINOR_VERSION >= 5))
  // Always clear prior limit flags before refreshing budgets so a previously hit limit does not
  // permanently brick subsequent safe-mode evaluations.
  const auto kLimitCmd = static_cast<unsigned int>(TCL_LIMIT_COMMANDS);
  const auto kLimitTime = static_cast<unsigned int>(TCL_LIMIT_TIME);
  Tcl_LimitTypeReset(interp, static_cast<int>(kLimitCmd | kLimitTime));
  unsigned int active_types = 0u;
  if (state.opts.safe_command_limit > 0) {
    int64_t base_cmds = 0;
    Tcl_Interp* parent = state.guard.parent;
    if (parent != nullptr) {
      if (Tcl_EvalEx(parent, "safe invokehidden __svpp_orig_cmdcount", -1, TCL_EVAL_GLOBAL) ==
          TCL_OK) {
        uint64_t parsed_cmds = 0;
        if (ParseU64Strict(ObjToView(Tcl_GetObjResult(parent)), parsed_cmds)) {
          base_cmds = static_cast<int64_t>(std::min<uint64_t>(
              parsed_cmds, static_cast<uint64_t>(std::numeric_limits<int64_t>::max() / 2)));
        }
      }
      Tcl_ResetResult(parent);
    }
    const int64_t total_limit = base_cmds + static_cast<int64_t>(state.opts.safe_command_limit);
    const int clamped_limit = static_cast<int>(
        std::min<int64_t>(total_limit, static_cast<int64_t>(std::numeric_limits<int>::max())));
    Tcl_LimitSetCommands(interp, clamped_limit);
    Tcl_LimitSetGranularity(interp, TCL_LIMIT_COMMANDS, 1);
    active_types |= kLimitCmd;
  }
  if (state.opts.safe_timeout_ms > 0) {
    Tcl_Time deadline{};
    Tcl_GetTime(&deadline);
    const int64_t add_sec = static_cast<int64_t>(state.opts.safe_timeout_ms) / 1000;
    const int64_t add_usec = (static_cast<int64_t>(state.opts.safe_timeout_ms) % 1000) * 1000;
    deadline.sec += static_cast<long>(add_sec);
    deadline.usec += static_cast<long>(add_usec);
    if (deadline.usec >= 1'000'000) {
      deadline.sec += deadline.usec / 1'000'000;
      deadline.usec %= 1'000'000;
    }
    Tcl_LimitSetTime(interp, &deadline);
    Tcl_LimitSetGranularity(interp, TCL_LIMIT_TIME, 1);
    active_types |= kLimitTime;
  }
  if (active_types != 0u) {
    Tcl_LimitTypeSet(interp, static_cast<int>(active_types));
  }
#endif
}

void RegisterObjCommand(Tcl_Interp* interp, const char* name, TclObjHandler handler) {
  auto slot = std::make_shared<CommandSlot>();
  slot->handler = std::move(handler);
  auto* holder = new CommandClientData{std::move(slot)};
#if defined(TCL_MAJOR_VERSION) && (TCL_MAJOR_VERSION >= 9)
  Tcl_Command cmd =
      Tcl_CreateObjCommand2(interp, name, &ObjCmdTrampoline, holder, &ObjCmdDeleteProc);
#else
  Tcl_Command cmd =
      Tcl_CreateObjCommand(interp, name, &ObjCmdTrampoline, holder, &ObjCmdDeleteProc);
#endif
  if (cmd == nullptr) {
    delete holder;
  }
}

int TriggerQuitUnwind(Tcl_Interp* interp) {
#if defined(TCL_MAJOR_VERSION) && \
    ((TCL_MAJOR_VERSION > 8) || (TCL_MAJOR_VERSION == 8 && TCL_MINOR_VERSION >= 6))
  if (interp != nullptr) {
    (void)Tcl_CancelEval(interp, nullptr, nullptr, TCL_CANCEL_UNWIND);
  }
#endif
  if (interp != nullptr) {
    SetResultStr(interp, "svpp: quit requested");
  }
  return TCL_ERROR;
}

control::StopActionCallback MakeStopCallback(EngineState& state, Tcl_Interp* interp) {
  return [&state, interp](uint32_t /*bp_id*/, std::string_view script,
                          bool& stop_requested) -> Status {
    const std::string script_copy(script);
    auto res =
        EvalScriptOnInterp(state, interp, script_copy, TCL_EVAL_GLOBAL, /*refresh_limits=*/false);
    if (!res.has_value()) {
      stop_requested = true;
      return std::unexpected(res.error());
    }
    if (state.quit_requested) {
      stop_requested = true;
    }
    return OkStatus();
  };
}

control::StopConditionCallback MakeStopConditionCallback(EngineState& state, Tcl_Interp* interp) {
  return [&state, interp](uint32_t /*bp_id*/, std::string_view expr) -> Result<bool> {
    if (interp == nullptr) {
      return std::unexpected(Error::Make(ErrorCode::kRuntime, "Tcl interpreter is null"));
    }
    if (expr.size() > static_cast<size_t>(std::numeric_limits<SvppTclSize>::max())) {
      return std::unexpected(
          Error::Make(ErrorCode::kInvalidOption, "Tcl watchpoint condition exceeds maximum size"));
    }
    ScopedTclPreserve preserve(interp);
    Tcl_Obj* cmd_obj = Tcl_NewStringObj("::expr", 6);
    Tcl_Obj* expr_obj =
        Tcl_NewStringObj(expr.empty() ? "" : expr.data(), static_cast<SvppTclSize>(expr.size()));
    Tcl_IncrRefCount(cmd_obj);
    Tcl_IncrRefCount(expr_obj);
    std::array<Tcl_Obj*, 2> objv = {cmd_obj, expr_obj};
    const int rc = Tcl_EvalObjv(interp, 2, objv.data(), TCL_EVAL_GLOBAL);
    Tcl_DecrRefCount(expr_obj);
    Tcl_DecrRefCount(cmd_obj);
    if (state.quit_requested) {
      Tcl_ResetResult(interp);
      return false;
    }
    if (rc != TCL_OK) {
      const std::string res(ObjToView(Tcl_GetObjResult(interp)));
      const char* err_info = Tcl_GetVar(interp, "errorInfo", TCL_GLOBAL_ONLY);
      const std::string detail_msg =
          (err_info != nullptr && *err_info != '\0') ? std::string(err_info) : res;
      return std::unexpected(Error::Make(
          ErrorCode::kRuntime, fmt::format("Tcl watchpoint condition error: {}", detail_msg)));
    }
    int bool_val = 0;
    if (Tcl_GetBooleanFromObj(interp, Tcl_GetObjResult(interp), &bool_val) != TCL_OK) {
      const std::string res(ObjToView(Tcl_GetObjResult(interp)));
      return std::unexpected(Error::Make(
          ErrorCode::kRuntime, fmt::format("Tcl watchpoint condition is not boolean: {}", res)));
    }
    return bool_val != 0;
  };
}

Result<std::string> EvalScriptOnInterp(EngineState& state, Tcl_Interp* interp,
                                       std::string_view script, int eval_flags,
                                       bool refresh_limits) {
  if (interp == nullptr) {
    return std::unexpected(Error::Make(ErrorCode::kRuntime, "Tcl interpreter is null"));
  }
  if (script.size() > static_cast<size_t>(std::numeric_limits<SvppTclSize>::max())) {
    return std::unexpected(
        Error::Make(ErrorCode::kInvalidOption, "Tcl script exceeds maximum supported size"));
  }
  ScopedTclPreserve preserve(interp);
  if (refresh_limits) {
    RefreshSafeEvalLimits(state, interp);
  }
  const int rc = Tcl_EvalEx(interp, script.empty() ? "" : script.data(),
                            static_cast<SvppTclSize>(script.size()), eval_flags);
  if (state.quit_requested) {
    Tcl_ResetResult(interp);
    return std::string{};
  }
  std::string res(ObjToView(Tcl_GetObjResult(interp)));
  if (rc == TCL_RETURN) {
    int return_code = TCL_OK;
    std::string err_detail;
    Tcl_Obj* opts_dict = Tcl_GetReturnOptions(interp, rc);
    if (opts_dict != nullptr) {
      Tcl_IncrRefCount(opts_dict);
      Tcl_Obj* code_key = Tcl_NewStringObj("-code", 5);
      Tcl_IncrRefCount(code_key);
      Tcl_Obj* code_val = nullptr;
      if (Tcl_DictObjGet(nullptr, opts_dict, code_key, &code_val) == TCL_OK &&
          code_val != nullptr) {
        (void)Tcl_GetIntFromObj(nullptr, code_val, &return_code);
      }
      Tcl_DecrRefCount(code_key);
      if (return_code == TCL_ERROR) {
        Tcl_Obj* info_key = Tcl_NewStringObj("-errorinfo", 10);
        Tcl_IncrRefCount(info_key);
        Tcl_Obj* info_val = nullptr;
        if (Tcl_DictObjGet(nullptr, opts_dict, info_key, &info_val) == TCL_OK &&
            info_val != nullptr) {
          const std::string_view info_sv = ObjToView(info_val);
          if (!info_sv.empty()) {
            err_detail.assign(info_sv);
          }
        }
        Tcl_DecrRefCount(info_key);
      }
      Tcl_DecrRefCount(opts_dict);
    }
    if (return_code == TCL_ERROR) {
      const std::string detail_msg = err_detail.empty() ? res : err_detail;
      return std::unexpected(
          Error::Make(ErrorCode::kRuntime, fmt::format("Tcl error: {}", detail_msg)));
    }
    if (return_code != TCL_OK && return_code != TCL_RETURN) {
      return std::unexpected(
          Error::Make(ErrorCode::kRuntime,
                      fmt::format("Tcl error: unexpected return code {} ({})", return_code, res)));
    }
    return res;
  }
  if (rc == TCL_ERROR) {
    const char* err_info = Tcl_GetVar(interp, "errorInfo", TCL_GLOBAL_ONLY);
    const std::string detail_msg =
        (err_info != nullptr && *err_info != '\0') ? std::string(err_info) : res;
    return std::unexpected(
        Error::Make(ErrorCode::kRuntime, fmt::format("Tcl error: {}", detail_msg)));
  }
  if (rc != TCL_OK) {
    return std::unexpected(
        Error::Make(ErrorCode::kRuntime,
                    fmt::format("Tcl error: unexpected completion code {} ({})", rc, res)));
  }
  return res;
}

}  // namespace detail

std::string_view TclFlavorName(TclFlavor flavor) noexcept {
  switch (flavor) {
    case TclFlavor::kAuto:
      return "auto";
    case TclFlavor::kSvpp:
      return "svpp";
    case TclFlavor::kUcli:
      return "ucli";
    case TclFlavor::kProbe:
      return "probe";
    case TclFlavor::kDo:
      return "do";
  }
  return "auto";
}

Result<TclFlavor> ParseTclFlavor(std::string_view raw) {
  const std::string low = base::ToLowerAscii(base::TrimAscii(raw));
  if (low.empty() || low == "auto") {
    return TclFlavor::kAuto;
  }
  if (low == "svpp") {
    return TclFlavor::kSvpp;
  }
  if (low == "ucli") {
    return TclFlavor::kUcli;
  }
  if (low == "probe" || low == "database") {
    return TclFlavor::kProbe;
  }
  if (low == "do" || low == "script") {
    return TclFlavor::kDo;
  }
  return std::unexpected(Error::Make(
      ErrorCode::kInvalidOption,
      fmt::format("unknown --tcl-flavor '{}' (expected auto|svpp|ucli|probe|do)", raw)));
}

struct TclEngine::Impl {
  detail::EngineState state;
  Impl(control::SimController& c, TclOptions o) : state(c, o) {}
};

TclEngine::TclEngine(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}

TclEngine::~TclEngine() = default;

Result<std::unique_ptr<TclEngine>> TclEngine::Create(control::SimController& controller,
                                                     TclOptions options) {
  detail::EnsureTclExecutableInitialized();
  auto impl = std::make_unique<Impl>(controller, options);

  Tcl_Interp* raw = nullptr;
  if (options.safe_interp) {
    Tcl_Interp* parent = Tcl_CreateInterp();
    if (parent == nullptr) {
      return std::unexpected(Error::Make(ErrorCode::kRuntime, "Tcl_CreateInterp() failed"));
    }
    if (Tcl_Init(parent) != TCL_OK) {
      Tcl_ResetResult(parent);
    }
#if defined(TCL_MAJOR_VERSION) && (TCL_MAJOR_VERSION >= 9)
    raw = Tcl_CreateChild(parent, "safe", 1);
#else
    raw = Tcl_CreateSlave(parent, "safe", 1);
#endif
    if (raw == nullptr) {
      Tcl_DeleteInterp(parent);
      return std::unexpected(
          Error::Make(ErrorCode::kRuntime, "failed to create safe child Tcl interpreter"));
    }
    impl->state.guard = detail::InterpGuard(raw, parent);

    // Hide `::tcl::info::cmdcount` in the safe child so untrusted scripts cannot tamper with
    // the command counter queried by `RefreshSafeEvalLimits`, while exposing `info cmdcount`
    // back to safe scripts via a parent-side alias.
    if (Tcl_EvalEx(raw, "rename ::tcl::info::cmdcount ::__svpp_orig_cmdcount", -1,
                   TCL_EVAL_GLOBAL) != TCL_OK ||
        Tcl_HideCommand(raw, "__svpp_orig_cmdcount", "__svpp_orig_cmdcount") != TCL_OK) {
      return std::unexpected(Error::Make(
          ErrorCode::kRuntime, "failed to hide ::tcl::info::cmdcount in safe Tcl interpreter"));
    }
    if (Tcl_EvalEx(parent,
                   "interp alias safe ::tcl::info::cmdcount {} safe invokehidden "
                   "__svpp_orig_cmdcount",
                   -1, TCL_EVAL_GLOBAL) != TCL_OK) {
      return std::unexpected(Error::Make(
          ErrorCode::kRuntime, "failed to alias ::tcl::info::cmdcount in safe Tcl interpreter"));
    }
    Tcl_ResetResult(parent);

    // Remove `::interp` from the safe child so scripts cannot create nested sub-interpreters or
    // manipulate interpreter limits.
    if (Tcl_EvalEx(raw, "if {[llength [info commands ::interp]] > 0} { rename ::interp \"\" }", -1,
                   TCL_EVAL_GLOBAL) != TCL_OK) {
      return std::unexpected(
          Error::Make(ErrorCode::kRuntime, "failed to remove ::interp in safe Tcl interpreter"));
    }
    Tcl_ResetResult(raw);
  } else {
    raw = Tcl_CreateInterp();
    if (raw == nullptr) {
      return std::unexpected(Error::Make(ErrorCode::kRuntime, "Tcl_CreateInterp() failed"));
    }
    impl->state.guard = detail::InterpGuard(raw);
    // Tolerate headless/minimal environments where init.tcl is absent, resetting stale errors.
    if (Tcl_Init(raw) != TCL_OK) {
      Tcl_ResetResult(raw);
    }
  }

  detail::RegisterCanonicalCommands(impl->state);
  SVPP_RETURN_IF_ERROR(detail::InstallDialectShims(impl->state));

  // Apply safe-mode recursion limit AFTER shim installation; per-eval command and wall-clock
  // limits are refreshed on every top-level `EvalScriptOnInterp`.
  if (options.safe_interp) {
    const int rec_limit = std::max(16, options.safe_recursion_limit);
    (void)Tcl_SetRecursionLimit(raw, static_cast<detail::SvppTclSize>(rec_limit));
    detail::RefreshSafeEvalLimits(impl->state, raw);
  }

  return std::unique_ptr<TclEngine>(new TclEngine(std::move(impl)));
}

Result<std::string> TclEngine::EvalString(std::string_view script) {
  return detail::EvalScriptOnInterp(impl_->state, impl_->state.guard.interp, script);
}

Result<std::string> TclEngine::EvalFile(const std::filesystem::path& path) {
  const std::string path_str = path.string();
  if (path_str.empty() || path_str.find('\0') != std::string::npos) {
    return std::unexpected(
        Error::Make(ErrorCode::kInvalidOption, "Tcl script path is empty or contains NUL"));
  }
  std::error_code ec;
  if (!std::filesystem::is_regular_file(path, ec) || ec) {
    return std::unexpected(Error::Make(
        ErrorCode::kIo, fmt::format("Tcl script '{}' is not a readable regular file", path_str)));
  }
  std::ifstream ifs(path, std::ios::binary);
  if (!ifs.good()) {
    return std::unexpected(
        Error::Make(ErrorCode::kIo, fmt::format("cannot open Tcl script '{}'", path_str)));
  }
  std::ostringstream ss;
  ss << ifs.rdbuf();
  if (ifs.bad()) {
    return std::unexpected(
        Error::Make(ErrorCode::kIo, fmt::format("failed reading Tcl script '{}'", path_str)));
  }
  return EvalString(ss.str());
}

int TclEngine::RunInteractiveLoop(std::istream& in, std::ostream& out) {
#ifdef _WIN32
  const bool interactive_tty = (&in == &std::cin) && (::_isatty(::_fileno(stdin)) != 0);
#else
  const bool interactive_tty = (&in == &std::cin) && (::isatty(STDIN_FILENO) != 0);
#endif
  std::ostream& err_out = (&out == &std::cout) ? impl_->state.Err() : out;

  if (interactive_tty) {
    out << fmt::format("sv++ Tcl console (flavor={}, type 'help' or 'quit')\n",
                       TclFlavorName(impl_->state.opts.flavor));
  }

  std::string buffer;
  std::string line;
  while (!impl_->state.quit_requested) {
    if (interactive_tty) {
      out << (buffer.empty() ? "sv++> " : "....> ") << std::flush;
    }
    if (!std::getline(in, line)) {
      break;
    }
    if (line.find('\0') != std::string::npos) {
      err_out << Error::Make(ErrorCode::kInvalidOption,
                             "interactive input contains embedded NUL byte")
                     .Format()
              << '\n';
      err_out.flush();
      buffer.clear();
      continue;
    }
    buffer.append(line);
    buffer.push_back('\n');
    if (Tcl_CommandComplete(buffer.c_str()) == 0) {
      continue;
    }
    const std::string_view trimmed = base::TrimAscii(buffer);
    if (!trimmed.empty()) {
      auto res = EvalString(buffer);
      if (!res.has_value()) {
        err_out << res.error().Format() << '\n';
        err_out.flush();
      } else if (!res->empty()) {
        out << *res << '\n';
        out.flush();
      }
    }
    buffer.clear();
  }
  if (!buffer.empty() && !impl_->state.quit_requested) {
    const std::string_view trimmed = base::TrimAscii(buffer);
    if (!trimmed.empty()) {
      auto res = EvalString(buffer);
      if (!res.has_value()) {
        err_out << res.error().Format() << '\n';
        err_out.flush();
      } else if (!res->empty()) {
        out << *res << '\n';
        out.flush();
      }
    }
  }
  return impl_->state.exit_code;
}

bool TclEngine::QuitRequested() const noexcept {
  return impl_->state.quit_requested;
}

int TclEngine::ExitCode() const noexcept {
  return impl_->state.exit_code;
}

TclFlavor TclEngine::Flavor() const noexcept {
  return impl_->state.opts.flavor;
}

}  // namespace svpp::tcl
