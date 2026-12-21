/// @file ui.cpp
/// @brief Implementation of `UiState`/`UiCommand` JSON serialization, `HeadlessUiBridge`,
///        atomic POSIX file writes (`WriteAtomicFile`), and `FileMailboxUiBridge`.

#include "svpp/base/ui.hpp"

#include <fmt/format.h>
#ifdef _WIN32
#include <process.h>
#else
#include <unistd.h>
#endif
#include <yyjson.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <sstream>
#include <thread>

namespace svpp {

namespace {

long CurrentProcessId() noexcept {
#ifdef _WIN32
  return static_cast<long>(::_getpid());
#else
  return static_cast<long>(::getpid());
#endif
}

struct MutDocDeleter {
  void operator()(yyjson_mut_doc* doc) const noexcept {
    if (doc != nullptr) {
      yyjson_mut_doc_free(doc);
    }
  }
};

struct DocDeleter {
  void operator()(yyjson_doc* doc) const noexcept {
    if (doc != nullptr) {
      yyjson_doc_free(doc);
    }
  }
};

using MutDocPtr = std::unique_ptr<yyjson_mut_doc, MutDocDeleter>;
using DocPtr = std::unique_ptr<yyjson_doc, DocDeleter>;

std::string WriteMutDoc(yyjson_mut_doc* doc) {
  size_t len = 0;
  char* raw = yyjson_mut_write(doc, YYJSON_WRITE_NOFLAG, &len);
  if (raw == nullptr) {
    return "{}";
  }
  std::string out(raw, len);
  std::free(raw);
  return out;
}

void AddOptStr(yyjson_mut_doc* doc, yyjson_mut_val* obj, const char* key,
               const std::optional<std::string>& opt) {
  if (opt.has_value()) {
    yyjson_mut_obj_add_strncpy(doc, obj, key, opt->data(), opt->size());
  } else {
    yyjson_mut_obj_add_null(doc, obj, key);
  }
}

void AddOptU64(yyjson_mut_doc* doc, yyjson_mut_val* obj, const char* key,
               const std::optional<uint64_t>& opt) {
  if (opt.has_value()) {
    yyjson_mut_obj_add_uint(doc, obj, key, *opt);
  } else {
    yyjson_mut_obj_add_null(doc, obj, key);
  }
}

void AddStrVec(yyjson_mut_doc* doc, yyjson_mut_val* obj, const char* key,
               const std::vector<std::string>& items) {
  yyjson_mut_val* arr = yyjson_mut_arr(doc);
  if (arr == nullptr) {
    return;
  }
  for (const std::string& item : items) {
    yyjson_mut_arr_add_strncpy(doc, arr, item.data(), item.size());
  }
  yyjson_mut_obj_add_val(doc, obj, key, arr);
}

std::optional<std::string> ReadOptStr(yyjson_val* obj, const char* key) {
  yyjson_val* v = yyjson_obj_get(obj, key);
  if (v == nullptr || yyjson_is_null(v) || !yyjson_is_str(v)) {
    return std::nullopt;
  }
  return std::string(yyjson_get_str(v), yyjson_get_len(v));
}

std::optional<uint64_t> ReadOptU64(yyjson_val* obj, const char* key) {
  yyjson_val* v = yyjson_obj_get(obj, key);
  if (v == nullptr || yyjson_is_null(v) || !yyjson_is_uint(v)) {
    return std::nullopt;
  }
  return yyjson_get_uint(v);
}

std::vector<std::string> ReadStrVec(yyjson_val* obj, const char* key) {
  std::vector<std::string> out;
  yyjson_val* arr = yyjson_obj_get(obj, key);
  if (arr == nullptr || !yyjson_is_arr(arr)) {
    return out;
  }
  size_t idx = 0;
  size_t max = 0;
  yyjson_val* elem = nullptr;
  yyjson_arr_foreach(arr, idx, max, elem) {
    if (yyjson_is_str(elem)) {
      out.emplace_back(yyjson_get_str(elem), yyjson_get_len(elem));
    }
  }
  return out;
}

AnnotationSeverity ParseSeverity(std::string_view s) noexcept {
  if (s == "warning") {
    return AnnotationSeverity::kWarning;
  }
  if (s == "error") {
    return AnnotationSeverity::kError;
  }
  return AnnotationSeverity::kInfo;
}

std::optional<std::string> ReadFileString(const std::filesystem::path& path) {
  std::ifstream in(path, std::ios::binary);
  if (!in.is_open()) {
    return std::nullopt;
  }
  std::ostringstream ss;
  ss << in.rdbuf();
  return ss.str();
}

}  // namespace

std::string_view AnnotationSeverityName(AnnotationSeverity sev) noexcept {
  switch (sev) {
    case AnnotationSeverity::kInfo:
      return "info";
    case AnnotationSeverity::kWarning:
      return "warning";
    case AnnotationSeverity::kError:
      return "error";
  }
  return "info";
}

std::string UiState::ToJson() const {
  MutDocPtr doc(yyjson_mut_doc_new(nullptr));
  if (!doc) {
    return "{}";
  }
  yyjson_mut_val* root = yyjson_mut_obj(doc.get());
  if (root == nullptr) {
    return "{}";
  }
  yyjson_mut_doc_set_root(doc.get(), root);

  yyjson_mut_obj_add_str(doc.get(), root, "schema", "svpp.ui_state/1");
  yyjson_mut_obj_add_uint(doc.get(), root, "revision", revision);
  yyjson_mut_obj_add_strncpy(doc.get(), root, "active_panel", active_panel.data(),
                             active_panel.size());
  AddOptStr(doc.get(), root, "session_id", session_id);

  if (yyjson_mut_val* vp = yyjson_mut_obj(doc.get()); vp != nullptr) {
    yyjson_mut_obj_add_uint(doc.get(), vp, "t_start", viewport.t_start);
    yyjson_mut_obj_add_uint(doc.get(), vp, "t_end", viewport.t_end);
    AddOptU64(doc.get(), vp, "cursor_primary", viewport.cursor_primary);
    AddOptU64(doc.get(), vp, "cursor_secondary", viewport.cursor_secondary);
    yyjson_mut_obj_add_val(doc.get(), root, "viewport", vp);
  }

  AddStrVec(doc.get(), root, "watched_signals", watched_signals);
  AddStrVec(doc.get(), root, "highlighted_cone", highlighted_cone);
  AddOptStr(doc.get(), root, "selected_scope", selected_scope);

  if (yyjson_mut_val* anns = yyjson_mut_arr(doc.get()); anns != nullptr) {
    for (const UiAnnotation& ann : annotations) {
      yyjson_mut_val* o = yyjson_mut_obj(doc.get());
      if (o == nullptr) {
        continue;
      }
      yyjson_mut_obj_add_uint(doc.get(), o, "id", ann.id);
      yyjson_mut_obj_add_uint(doc.get(), o, "time", ann.time);
      AddOptStr(doc.get(), o, "signal_path", ann.signal_path);
      yyjson_mut_obj_add_strncpy(doc.get(), o, "label", ann.label.data(), ann.label.size());
      const std::string_view sev = AnnotationSeverityName(ann.severity);
      yyjson_mut_obj_add_strncpy(doc.get(), o, "severity", sev.data(), sev.size());
      yyjson_mut_arr_add_val(anns, o);
    }
    yyjson_mut_obj_add_val(doc.get(), root, "annotations", anns);
  }

  if (yyjson_mut_val* decs = yyjson_mut_arr(doc.get()); decs != nullptr) {
    for (const UiDecision& dec : decisions) {
      yyjson_mut_val* o = yyjson_mut_obj(doc.get());
      if (o == nullptr) {
        continue;
      }
      yyjson_mut_obj_add_uint(doc.get(), o, "id", dec.id);
      yyjson_mut_obj_add_strncpy(doc.get(), o, "title", dec.title.data(), dec.title.size());
      yyjson_mut_obj_add_strncpy(doc.get(), o, "summary", dec.summary.data(), dec.summary.size());
      if (yyjson_mut_val* opts = yyjson_mut_arr(doc.get()); opts != nullptr) {
        for (const DecisionOption& opt : dec.options) {
          yyjson_mut_val* oo = yyjson_mut_obj(doc.get());
          if (oo == nullptr) {
            continue;
          }
          yyjson_mut_obj_add_strncpy(doc.get(), oo, "id", opt.id.data(), opt.id.size());
          yyjson_mut_obj_add_strncpy(doc.get(), oo, "label", opt.label.data(), opt.label.size());
          yyjson_mut_obj_add_strncpy(doc.get(), oo, "description", opt.description.data(),
                                     opt.description.size());
          yyjson_mut_arr_add_val(opts, oo);
        }
        yyjson_mut_obj_add_val(doc.get(), o, "options", opts);
      }

      if (yyjson_mut_val* st = yyjson_mut_obj(doc.get()); st != nullptr) {
        switch (dec.state) {
          case DecisionStateKind::kPending:
            yyjson_mut_obj_add_str(doc.get(), st, "state", "pending");
            break;
          case DecisionStateKind::kResolved:
            yyjson_mut_obj_add_str(doc.get(), st, "state", "resolved");
            AddOptStr(doc.get(), st, "option_id", dec.resolved_option_id);
            AddOptStr(doc.get(), st, "note", dec.resolved_note);
            break;
          case DecisionStateKind::kDismissed:
            yyjson_mut_obj_add_str(doc.get(), st, "state", "dismissed");
            break;
        }
        yyjson_mut_obj_add_val(doc.get(), o, "status", st);
      }
      yyjson_mut_arr_add_val(decs, o);
    }
    yyjson_mut_obj_add_val(doc.get(), root, "decisions", decs);
  }

  return WriteMutDoc(doc.get());
}

Result<UiState> UiState::FromJson(std::string_view json) {
  yyjson_read_err err{};
  DocPtr doc(yyjson_read_opts(const_cast<char*>(json.data()), json.size(), YYJSON_READ_NOFLAG,
                              nullptr, &err));
  if (!doc) {
    return std::unexpected(
        Error::Make(ErrorCode::kInvalidOption,
                    fmt::format("invalid UiState JSON at byte {}: {}", err.pos, err.msg)));
  }
  yyjson_val* root = yyjson_doc_get_root(doc.get());
  if (root == nullptr || !yyjson_is_obj(root)) {
    return std::unexpected(
        Error::Make(ErrorCode::kInvalidOption, "UiState root must be a JSON object"));
  }

  UiState st;
  st.revision = ReadOptU64(root, "revision").value_or(0);
  if (auto panel = ReadOptStr(root, "active_panel"); panel.has_value()) {
    st.active_panel = std::move(*panel);
  }
  st.session_id = ReadOptStr(root, "session_id");
  if (yyjson_val* vp = yyjson_obj_get(root, "viewport"); vp != nullptr && yyjson_is_obj(vp)) {
    st.viewport.t_start = ReadOptU64(vp, "t_start").value_or(0);
    st.viewport.t_end = ReadOptU64(vp, "t_end").value_or(100);
    st.viewport.cursor_primary = ReadOptU64(vp, "cursor_primary");
    st.viewport.cursor_secondary = ReadOptU64(vp, "cursor_secondary");
  }
  st.watched_signals = ReadStrVec(root, "watched_signals");
  st.highlighted_cone = ReadStrVec(root, "highlighted_cone");
  st.selected_scope = ReadOptStr(root, "selected_scope");

  if (yyjson_val* anns = yyjson_obj_get(root, "annotations");
      anns != nullptr && yyjson_is_arr(anns)) {
    size_t idx = 0;
    size_t max = 0;
    yyjson_val* elem = nullptr;
    yyjson_arr_foreach(anns, idx, max, elem) {
      if (!yyjson_is_obj(elem)) {
        continue;
      }
      UiAnnotation ann;
      ann.id = ReadOptU64(elem, "id").value_or(0);
      ann.time = ReadOptU64(elem, "time").value_or(0);
      ann.signal_path = ReadOptStr(elem, "signal_path");
      ann.label = ReadOptStr(elem, "label").value_or("");
      ann.severity = ParseSeverity(ReadOptStr(elem, "severity").value_or("info"));
      st.annotations.push_back(std::move(ann));
    }
  }

  if (yyjson_val* decs = yyjson_obj_get(root, "decisions");
      decs != nullptr && yyjson_is_arr(decs)) {
    size_t idx = 0;
    size_t max = 0;
    yyjson_val* elem = nullptr;
    yyjson_arr_foreach(decs, idx, max, elem) {
      if (!yyjson_is_obj(elem)) {
        continue;
      }
      UiDecision dec;
      dec.id = ReadOptU64(elem, "id").value_or(0);
      dec.title = ReadOptStr(elem, "title").value_or("");
      dec.summary = ReadOptStr(elem, "summary").value_or("");
      if (yyjson_val* opts = yyjson_obj_get(elem, "options");
          opts != nullptr && yyjson_is_arr(opts)) {
        size_t oidx = 0;
        size_t omax = 0;
        yyjson_val* oe = nullptr;
        yyjson_arr_foreach(opts, oidx, omax, oe) {
          if (!yyjson_is_obj(oe)) {
            continue;
          }
          dec.options.push_back(DecisionOption{
              .id = ReadOptStr(oe, "id").value_or(""),
              .label = ReadOptStr(oe, "label").value_or(""),
              .description = ReadOptStr(oe, "description").value_or(""),
          });
        }
      }
      if (yyjson_val* status = yyjson_obj_get(elem, "status");
          status != nullptr && yyjson_is_obj(status)) {
        const std::string kind = ReadOptStr(status, "state").value_or("pending");
        if (kind == "resolved") {
          dec.state = DecisionStateKind::kResolved;
          dec.resolved_option_id = ReadOptStr(status, "option_id");
          dec.resolved_note = ReadOptStr(status, "note");
        } else if (kind == "dismissed") {
          dec.state = DecisionStateKind::kDismissed;
        }
      }
      st.decisions.push_back(std::move(dec));
    }
  }

  return st;
}

std::string UiCommandToJson(const UiCommand& cmd) {
  MutDocPtr doc(yyjson_mut_doc_new(nullptr));
  if (!doc) {
    return "{}";
  }
  yyjson_mut_val* root = yyjson_mut_obj(doc.get());
  if (root == nullptr) {
    return "{}";
  }
  yyjson_mut_doc_set_root(doc.get(), root);

  std::visit(
      [&](const auto& c) {
        using T = std::decay_t<decltype(c)>;
        if constexpr (std::is_same_v<T, CmdSetPanel>) {
          yyjson_mut_obj_add_str(doc.get(), root, "action", "set_panel");
          yyjson_mut_obj_add_strncpy(doc.get(), root, "panel", c.panel.data(), c.panel.size());
        } else if constexpr (std::is_same_v<T, CmdFocusTime>) {
          yyjson_mut_obj_add_str(doc.get(), root, "action", "focus_time");
          yyjson_mut_obj_add_uint(doc.get(), root, "t_start", c.t_start);
          yyjson_mut_obj_add_uint(doc.get(), root, "t_end", c.t_end);
          AddOptU64(doc.get(), root, "cursor_primary", c.cursor_primary);
          AddOptU64(doc.get(), root, "cursor_secondary", c.cursor_secondary);
        } else if constexpr (std::is_same_v<T, CmdAddSignals>) {
          yyjson_mut_obj_add_str(doc.get(), root, "action", "add_signals");
          AddStrVec(doc.get(), root, "signals", c.signals);
        } else if constexpr (std::is_same_v<T, CmdSetWatchedSignals>) {
          yyjson_mut_obj_add_str(doc.get(), root, "action", "set_watched_signals");
          AddStrVec(doc.get(), root, "signals", c.signals);
        } else if constexpr (std::is_same_v<T, CmdRemoveSignals>) {
          yyjson_mut_obj_add_str(doc.get(), root, "action", "remove_signals");
          AddStrVec(doc.get(), root, "signals", c.signals);
        } else if constexpr (std::is_same_v<T, CmdHighlightCone>) {
          yyjson_mut_obj_add_str(doc.get(), root, "action", "highlight_cone");
          AddStrVec(doc.get(), root, "signals", c.signals);
        } else if constexpr (std::is_same_v<T, CmdSelectScope>) {
          yyjson_mut_obj_add_str(doc.get(), root, "action", "select_scope");
          yyjson_mut_obj_add_strncpy(doc.get(), root, "scope", c.scope.data(), c.scope.size());
        } else if constexpr (std::is_same_v<T, CmdAddAnnotation>) {
          yyjson_mut_obj_add_str(doc.get(), root, "action", "add_annotation");
          yyjson_mut_obj_add_uint(doc.get(), root, "time", c.time);
          AddOptStr(doc.get(), root, "signal_path", c.signal_path);
          yyjson_mut_obj_add_strncpy(doc.get(), root, "label", c.label.data(), c.label.size());
          const std::string_view sev = AnnotationSeverityName(c.severity);
          yyjson_mut_obj_add_strncpy(doc.get(), root, "severity", sev.data(), sev.size());
        } else if constexpr (std::is_same_v<T, CmdClearAnnotations>) {
          yyjson_mut_obj_add_str(doc.get(), root, "action", "clear_annotations");
        } else if constexpr (std::is_same_v<T, CmdProposeDecision>) {
          yyjson_mut_obj_add_str(doc.get(), root, "action", "propose_decision");
          yyjson_mut_obj_add_strncpy(doc.get(), root, "title", c.title.data(), c.title.size());
          yyjson_mut_obj_add_strncpy(doc.get(), root, "summary", c.summary.data(),
                                     c.summary.size());
          if (yyjson_mut_val* opts = yyjson_mut_arr(doc.get()); opts != nullptr) {
            for (const DecisionOption& opt : c.options) {
              yyjson_mut_val* oo = yyjson_mut_obj(doc.get());
              if (oo == nullptr) {
                continue;
              }
              yyjson_mut_obj_add_strncpy(doc.get(), oo, "id", opt.id.data(), opt.id.size());
              yyjson_mut_obj_add_strncpy(doc.get(), oo, "label", opt.label.data(),
                                         opt.label.size());
              yyjson_mut_obj_add_strncpy(doc.get(), oo, "description", opt.description.data(),
                                         opt.description.size());
              yyjson_mut_arr_add_val(opts, oo);
            }
            yyjson_mut_obj_add_val(doc.get(), root, "options", opts);
          }
        } else if constexpr (std::is_same_v<T, CmdResolveDecision>) {
          yyjson_mut_obj_add_str(doc.get(), root, "action", "resolve_decision");
          yyjson_mut_obj_add_uint(doc.get(), root, "decision_id", c.decision_id);
          yyjson_mut_obj_add_strncpy(doc.get(), root, "option_id", c.option_id.data(),
                                     c.option_id.size());
          AddOptStr(doc.get(), root, "note", c.note);
        } else if constexpr (std::is_same_v<T, CmdDismissDecision>) {
          yyjson_mut_obj_add_str(doc.get(), root, "action", "dismiss_decision");
          yyjson_mut_obj_add_uint(doc.get(), root, "decision_id", c.decision_id);
        }
      },
      cmd);

  return WriteMutDoc(doc.get());
}

Result<UiCommand> UiCommandFromJson(std::string_view json) {
  yyjson_read_err err{};
  DocPtr doc(yyjson_read_opts(const_cast<char*>(json.data()), json.size(), YYJSON_READ_NOFLAG,
                              nullptr, &err));
  if (!doc) {
    return std::unexpected(
        Error::Make(ErrorCode::kInvalidOption,
                    fmt::format("invalid UiCommand JSON at byte {}: {}", err.pos, err.msg)));
  }
  yyjson_val* root = yyjson_doc_get_root(doc.get());
  if (root == nullptr || !yyjson_is_obj(root)) {
    return std::unexpected(
        Error::Make(ErrorCode::kInvalidOption, "UiCommand root must be a JSON object"));
  }
  const auto action = ReadOptStr(root, "action");
  if (!action.has_value()) {
    return std::unexpected(
        Error::Make(ErrorCode::kInvalidOption, "UiCommand missing string field 'action'"));
  }

  if (*action == "set_panel") {
    return UiCommand{CmdSetPanel{ReadOptStr(root, "panel").value_or("waveform")}};
  }
  if (*action == "focus_time") {
    return UiCommand{CmdFocusTime{
        .t_start = ReadOptU64(root, "t_start").value_or(0),
        .t_end = ReadOptU64(root, "t_end").value_or(100),
        .cursor_primary = ReadOptU64(root, "cursor_primary"),
        .cursor_secondary = ReadOptU64(root, "cursor_secondary"),
    }};
  }
  if (*action == "add_signals") {
    return UiCommand{CmdAddSignals{.signals = ReadStrVec(root, "signals")}};
  }
  if (*action == "set_watched_signals") {
    return UiCommand{CmdSetWatchedSignals{.signals = ReadStrVec(root, "signals")}};
  }
  if (*action == "remove_signals") {
    return UiCommand{CmdRemoveSignals{.signals = ReadStrVec(root, "signals")}};
  }
  if (*action == "highlight_cone") {
    return UiCommand{CmdHighlightCone{.signals = ReadStrVec(root, "signals")}};
  }
  if (*action == "select_scope") {
    return UiCommand{CmdSelectScope{.scope = ReadOptStr(root, "scope").value_or("")}};
  }
  if (*action == "add_annotation") {
    return UiCommand{CmdAddAnnotation{
        .time = ReadOptU64(root, "time").value_or(0),
        .signal_path = ReadOptStr(root, "signal_path"),
        .label = ReadOptStr(root, "label").value_or(""),
        .severity = ParseSeverity(ReadOptStr(root, "severity").value_or("info")),
    }};
  }
  if (*action == "clear_annotations") {
    return UiCommand{CmdClearAnnotations{}};
  }
  if (*action == "propose_decision") {
    CmdProposeDecision c;
    c.title = ReadOptStr(root, "title").value_or("");
    c.summary = ReadOptStr(root, "summary").value_or("");
    if (yyjson_val* opts = yyjson_obj_get(root, "options");
        opts != nullptr && yyjson_is_arr(opts)) {
      size_t idx = 0;
      size_t max = 0;
      yyjson_val* oe = nullptr;
      yyjson_arr_foreach(opts, idx, max, oe) {
        if (yyjson_is_obj(oe)) {
          c.options.push_back(DecisionOption{
              .id = ReadOptStr(oe, "id").value_or(""),
              .label = ReadOptStr(oe, "label").value_or(""),
              .description = ReadOptStr(oe, "description").value_or(""),
          });
        }
      }
    }
    return UiCommand{std::move(c)};
  }
  if (*action == "resolve_decision") {
    return UiCommand{CmdResolveDecision{
        .decision_id = ReadOptU64(root, "decision_id").value_or(0),
        .option_id = ReadOptStr(root, "option_id").value_or(""),
        .note = ReadOptStr(root, "note"),
    }};
  }
  if (*action == "dismiss_decision") {
    return UiCommand{
        CmdDismissDecision{.decision_id = ReadOptU64(root, "decision_id").value_or(0)}};
  }
  return std::unexpected(Error::Make(ErrorCode::kInvalidOption,
                                     fmt::format("unknown UiCommand action '{}'", *action)));
}

HeadlessUiBridge::HeadlessUiBridge(std::optional<std::string> session_id) {
  state_.session_id = std::move(session_id);
}

void HeadlessUiBridge::BindSession(std::optional<std::string> session_id) {
  state_.session_id = std::move(session_id);
  ++state_.revision;
}

void HeadlessUiBridge::SyncFrom(UiState state) {
  for (const UiAnnotation& ann : state.annotations) {
    next_annotation_id_ = std::max(next_annotation_id_, ann.id);
  }
  for (const UiDecision& dec : state.decisions) {
    next_decision_id_ = std::max(next_decision_id_, dec.id);
  }
  state_ = std::move(state);
}

UiState HeadlessUiBridge::Snapshot() const {
  return state_;
}

UiState HeadlessUiBridge::Apply(const UiCommand& cmd) {
  std::visit(
      [&](const auto& c) {
        using T = std::decay_t<decltype(c)>;
        if constexpr (std::is_same_v<T, CmdSetPanel>) {
          state_.active_panel = c.panel;
        } else if constexpr (std::is_same_v<T, CmdFocusTime>) {
          state_.viewport = UiViewport{
              .t_start = c.t_start,
              .t_end = std::max(c.t_start, c.t_end),
              .cursor_primary = c.cursor_primary,
              .cursor_secondary = c.cursor_secondary,
          };
        } else if constexpr (std::is_same_v<T, CmdAddSignals>) {
          for (const std::string& p : c.signals) {
            if (std::ranges::find(state_.watched_signals, p) == state_.watched_signals.end()) {
              state_.watched_signals.push_back(p);
            }
          }
        } else if constexpr (std::is_same_v<T, CmdSetWatchedSignals>) {
          state_.watched_signals.clear();
          for (const std::string& p : c.signals) {
            if (std::ranges::find(state_.watched_signals, p) == state_.watched_signals.end()) {
              state_.watched_signals.push_back(p);
            }
          }
        } else if constexpr (std::is_same_v<T, CmdRemoveSignals>) {
          std::erase_if(state_.watched_signals, [&](const std::string& existing) {
            return std::ranges::find(c.signals, existing) != c.signals.end();
          });
        } else if constexpr (std::is_same_v<T, CmdHighlightCone>) {
          state_.highlighted_cone = c.signals;
        } else if constexpr (std::is_same_v<T, CmdSelectScope>) {
          state_.selected_scope = c.scope;
        } else if constexpr (std::is_same_v<T, CmdAddAnnotation>) {
          ++next_annotation_id_;
          state_.annotations.push_back(UiAnnotation{
              .id = next_annotation_id_,
              .time = c.time,
              .signal_path = c.signal_path,
              .label = c.label,
              .severity = c.severity,
          });
        } else if constexpr (std::is_same_v<T, CmdClearAnnotations>) {
          state_.annotations.clear();
        } else if constexpr (std::is_same_v<T, CmdProposeDecision>) {
          ++next_decision_id_;
          state_.decisions.push_back(UiDecision{
              next_decision_id_,
              c.title,
              c.summary,
              c.options,
              DecisionStateKind::kPending,
              std::nullopt,
              std::nullopt,
          });
        } else if constexpr (std::is_same_v<T, CmdResolveDecision>) {
          for (UiDecision& dec : state_.decisions) {
            if (dec.id == c.decision_id) {
              dec.state = DecisionStateKind::kResolved;
              dec.resolved_option_id = c.option_id;
              dec.resolved_note = c.note;
              break;
            }
          }
        } else if constexpr (std::is_same_v<T, CmdDismissDecision>) {
          for (UiDecision& dec : state_.decisions) {
            if (dec.id == c.decision_id) {
              dec.state = DecisionStateKind::kDismissed;
              break;
            }
          }
        }
      },
      cmd);

  ++state_.revision;
  return state_;
}

Status WriteAtomicFile(const std::filesystem::path& target, std::string_view content) {
  static std::atomic<uint64_t> tmp_seq{0};
  std::error_code ec;
  if (target.has_parent_path()) {
    std::filesystem::create_directories(target.parent_path(), ec);
    if (ec) {
      return std::unexpected(
          Error::Make(ErrorCode::kIo, fmt::format("create_directories failed: {}", ec.message())));
    }
  }
  const auto pid = CurrentProcessId();
  const auto now_ns = std::chrono::steady_clock::now().time_since_epoch().count();
  const uint64_t seq = tmp_seq.fetch_add(1, std::memory_order_relaxed);
  const std::filesystem::path tmp =
      target.parent_path() /
      fmt::format(".{}.tmp.{}.{}.{}", target.filename().string(), pid, now_ns, seq);
  {
    std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
    if (!out.is_open()) {
      return std::unexpected(
          Error::Make(ErrorCode::kIo, fmt::format("failed to open temp file {}", tmp.string())));
    }
    out.write(content.data(), static_cast<std::streamsize>(content.size()));
    out.flush();
    if (!out.good()) {
      std::error_code remove_ec;
      std::filesystem::remove(tmp, remove_ec);
      return std::unexpected(
          Error::Make(ErrorCode::kIo, fmt::format("failed to write temp file {}", tmp.string())));
    }
  }
  std::filesystem::rename(tmp, target, ec);
  if (ec) {
    std::error_code remove_ec;
    std::filesystem::remove(tmp, remove_ec);
    return std::unexpected(
        Error::Make(ErrorCode::kIo, fmt::format("atomic rename failed: {}", ec.message())));
  }
  return OkStatus();
}

FileMailboxUiBridge::FileMailboxUiBridge(std::filesystem::path bridge_dir,
                                         std::optional<std::string> session_id,
                                         std::chrono::milliseconds ack_timeout)
    : bridge_dir_(std::move(bridge_dir)),
      ack_timeout_(ack_timeout),
      fallback_(std::move(session_id)) {}

bool FileMailboxUiBridge::IsLiveHostPresent() const {
  std::error_code ec;
  const std::filesystem::path hb = bridge_dir_ / "heartbeat.json";
  if (!std::filesystem::is_regular_file(hb, ec)) {
    return false;
  }
  const auto mtime = std::filesystem::last_write_time(hb, ec);
  if (ec) {
    return false;
  }
  const auto age = std::filesystem::file_time_type::clock::now() - mtime;
  return age < std::chrono::seconds{15};
}

UiState FileMailboxUiBridge::Snapshot() const {
  if (IsLiveHostPresent()) {
    if (const auto raw = ReadFileString(bridge_dir_ / "ui_state.json"); raw.has_value()) {
      if (auto parsed = UiState::FromJson(*raw); parsed.has_value()) {
        fallback_.SyncFrom(*parsed);
        return *parsed;
      }
    }
  }
  return fallback_.Snapshot();
}

UiState FileMailboxUiBridge::Apply(const UiCommand& cmd) {
  if (!IsLiveHostPresent()) {
    return fallback_.Apply(cmd);
  }
  ++seq_;
  const auto id = fmt::format("{}-{}", CurrentProcessId(), seq_);
  const std::filesystem::path cmd_path =
      bridge_dir_ / "inbox" / fmt::format("cmd-{:06}-{}.json", seq_, id);
  const std::filesystem::path ack_path = bridge_dir_ / "outbox" / fmt::format("ack-{}.json", id);

  if (!WriteAtomicFile(cmd_path, UiCommandToJson(cmd)).has_value()) {
    return fallback_.Apply(cmd);
  }

  const auto deadline = std::chrono::steady_clock::now() + ack_timeout_;
  while (std::chrono::steady_clock::now() < deadline) {
    if (const auto raw = ReadFileString(ack_path); raw.has_value()) {
      std::error_code ec;
      std::filesystem::remove(ack_path, ec);
      if (auto parsed = UiState::FromJson(*raw); parsed.has_value()) {
        fallback_.SyncFrom(*parsed);
        return *parsed;
      }
      break;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds{10});
  }
  return fallback_.Apply(cmd);
}

}  // namespace svpp
