// =============================================================================
// studio_wcp.cpp — Waveform Control Protocol v0 (WCP), Hot-Reload & Active Loads
// =============================================================================
// Implements:
//   - `StudioController::DispatchWcpCommand` (`POST /api/wcp`):
//       greeting, get_item_list, get_item_info, add_items (with recursive scope
//       expansion), remove_items, set_item_color, cursor_set, goto_cursor,
//       set_viewport_to, focus_range, zoom_to_fit, load, reload
//   - `StudioController::ReloadWorkspace`: preserves watched signals & cursors
//   - `StudioController::TraceActiveLoadsJson`: Verdi-class downstream fan-out
//     load tracing at timestamp T (`svpp.loads/1`)
// =============================================================================

#include <fmt/format.h>
#include <yyjson.h>

#include <algorithm>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

#include "studio_controller.hpp"
#include "studio_controller_internal.hpp"

namespace svpp::studio {

namespace {

std::string FormatSourceLoc(const ir::SimDesign& design, const SourceLoc& loc) {
  const uint32_t eff_file = loc.HasExpansion() ? loc.expansion_file : loc.file;
  const uint32_t eff_line = loc.HasExpansion() ? loc.expansion_line : loc.line;
  if (eff_line == 0) {
    return {};
  }
  for (const auto& f : design.files) {
    if (f.id == eff_file && !f.path.empty()) {
      return fmt::format("{}:{}", f.path, eff_line);
    }
  }
  return fmt::format("line:{}", eff_line);
}

std::string_view ProcessKindName(ir::SimProcessKind kind) noexcept {
  switch (kind) {
    case ir::SimProcessKind::kInitial:
      return "initial";
    case ir::SimProcessKind::kAlways:
      return "always";
    case ir::SimProcessKind::kAlwaysComb:
      return "always_comb";
    case ir::SimProcessKind::kAlwaysFf:
      return "always_ff";
    case ir::SimProcessKind::kAlwaysLatch:
      return "always_latch";
    case ir::SimProcessKind::kContinuousAssign:
      return "assign";
    case ir::SimProcessKind::kGatePrimitive:
      return "gate";
    case ir::SimProcessKind::kFinal:
      return "final";
  }
  return "process";
}

bool ContainsSignalId(const std::vector<SignalId>& ids, SignalId target) noexcept {
  return std::ranges::any_of(ids, [target](SignalId s) { return s == target; });
}

void AddStr(yyjson_mut_doc* doc, yyjson_mut_val* obj, const char* key, std::string_view val) {
  yyjson_mut_obj_add_strncpy(doc, obj, key, val.data(), val.size());
}

void PushStr(yyjson_mut_doc* doc, yyjson_mut_val* arr, std::string_view val) {
  yyjson_mut_arr_add_strncpy(doc, arr, val.data(), val.size());
}

}  // namespace

Status StudioController::ReloadWorkspace() {
  std::optional<std::string> prev_demo;
  std::optional<uint64_t> prev_run_limit;
  std::optional<std::filesystem::path> prev_folder;
  std::string prev_source_path;
  std::vector<std::string> prev_watched;
  UiViewport prev_vp;
  {
    const std::scoped_lock lk(mu_);
    prev_demo = demo_key_;
    prev_run_limit = run_limit_;
    prev_folder = project_folder_;
    prev_source_path = source_path_;
    const UiState snap = ui_.Snapshot();
    prev_watched = snap.watched_signals;
    prev_vp = snap.viewport;
  }

  Status st = OkStatus();
  if (prev_demo.has_value() && !prev_demo->empty()) {
    st = LoadDemo(*prev_demo);
  } else if (prev_folder) {
    st = LoadFolder(*prev_folder, prev_run_limit);
  } else if (!prev_source_path.empty()) {
    st = LoadFile(std::filesystem::path(prev_source_path), prev_run_limit);
  } else {
    st = LoadDemo("x-origin");
  }
  SVPP_RETURN_IF_ERROR(st);

  // Restore user's watched signals (filtered to those still existing) and viewport cursors.
  std::string next_ui_json;
  {
    const std::scoped_lock lk(mu_);
    std::vector<std::string> kept;
    kept.reserve(prev_watched.size());
    for (const auto& sig : prev_watched) {
      if (wavedb_.FindSignal(sig).has_value() || design_.FindSignal(sig).has_value()) {
        kept.push_back(sig);
      }
    }
    if (!kept.empty()) {
      (void)ui_.Apply(CmdSetWatchedSignals{std::move(kept)});
    }
    const uint64_t max_t = std::max<uint64_t>(1, last_run_.end_time);
    const uint64_t t_start = std::min(prev_vp.t_start, max_t);
    const uint64_t t_end = std::max(t_start + 1, std::min(prev_vp.t_end, max_t));
    std::optional<uint64_t> c1 = prev_vp.cursor_primary;
    if (c1.has_value() && *c1 > max_t) {
      c1 = max_t;
    }
    std::optional<uint64_t> c2 = prev_vp.cursor_secondary;
    if (c2.has_value() && *c2 > max_t) {
      c2 = max_t;
    }
    (void)ui_.Apply(CmdFocusTime{t_start, t_end, c1, c2});
    PublishMailboxStateUnlocked();
    next_ui_json = ui_.Snapshot().ToJson();
  }
  PublishEvent("ui_state", std::move(next_ui_json));
  return OkStatus();
}

Result<std::string> StudioController::DispatchWcpCommand(std::string_view wcp_json) {
  yyjson_doc* doc = yyjson_read(wcp_json.data(), wcp_json.size(), 0);
  if (doc == nullptr) {
    return std::unexpected(Error::Make(ErrorCode::kInvalidOption, "WCP: invalid JSON payload"));
  }
  yyjson_val* root = yyjson_doc_get_root(doc);
  const auto cmd_opt = detail::OptStr(root, "command");
  const auto type_opt = detail::OptStr(root, "type");
  const std::string cmd = cmd_opt.value_or(type_opt.value_or(""));

  auto finish = [&](Result<std::string> res) -> Result<std::string> {
    yyjson_doc_free(doc);
    return res;
  };

  if (cmd == "greeting" || type_opt == "greeting") {
    yyjson_mut_doc* out = yyjson_mut_doc_new(nullptr);
    yyjson_mut_val* r = yyjson_mut_obj(out);
    yyjson_mut_doc_set_root(out, r);
    AddStr(out, r, "type", "greeting");
    AddStr(out, r, "version", "0");
    AddStr(out, r, "server", "svpp-studio");
    yyjson_mut_val* cmds = yyjson_mut_arr(out);
    for (const std::string_view c :
         {"get_item_list", "get_item_info", "add_items", "remove_items", "set_item_color",
          "cursor_set", "goto_cursor", "set_viewport_to", "focus_range", "zoom_to_fit", "load",
          "reload"}) {
      PushStr(out, cmds, c);
    }
    yyjson_mut_obj_add_val(out, r, "commands", cmds);
    return finish(detail::WriteMut(out));
  }

  if (cmd == "get_item_list") {
    const std::scoped_lock lk(mu_);
    const UiState st = ui_.Snapshot();
    yyjson_mut_doc* out = yyjson_mut_doc_new(nullptr);
    yyjson_mut_val* r = yyjson_mut_obj(out);
    yyjson_mut_doc_set_root(out, r);
    AddStr(out, r, "type", "response");
    AddStr(out, r, "command", "get_item_list");
    yyjson_mut_val* ids = yyjson_mut_arr(out);
    for (const auto& s : st.watched_signals) {
      PushStr(out, ids, s);
    }
    yyjson_mut_obj_add_val(out, r, "ids", ids);
    return finish(detail::WriteMut(out));
  }

  if (cmd == "get_item_info") {
    const std::vector<std::string> req_ids = detail::ParseStringArray(root, "ids");
    const std::scoped_lock lk(mu_);
    const uint64_t q_time = ui_.Snapshot().viewport.cursor_primary.value_or(last_run_.end_time);
    yyjson_mut_doc* out = yyjson_mut_doc_new(nullptr);
    yyjson_mut_val* r = yyjson_mut_obj(out);
    yyjson_mut_doc_set_root(out, r);
    AddStr(out, r, "type", "response");
    AddStr(out, r, "command", "get_item_info");
    yyjson_mut_val* results = yyjson_mut_arr(out);
    for (const auto& id : req_ids) {
      yyjson_mut_val* item = yyjson_mut_obj(out);
      AddStr(out, item, "id", id);
      const size_t dot = id.rfind('.');
      AddStr(
          out, item, "name",
          dot != std::string::npos ? std::string_view(id).substr(dot + 1) : std::string_view(id));
      uint32_t width = 1;
      if (const auto sid = design_.FindSignal(id); sid.has_value()) {
        width = design_.signals[sid->raw].width;
      }
      yyjson_mut_obj_add_uint(out, item, "width", width);
      if (const auto tv = wavedb_.ValueAtPath(id, q_time); tv.has_value()) {
        AddStr(out, item, "value", tv->value.FormatCompactSv());
      } else {
        AddStr(out, item, "value", "1'bx");
      }
      yyjson_mut_arr_add_val(results, item);
    }
    yyjson_mut_obj_add_val(out, r, "results", results);
    return finish(detail::WriteMut(out));
  }

  if (cmd == "add_items" || cmd == "add_variables" || cmd == "add_scope") {
    std::vector<std::string> raw_items = detail::ParseStringArray(root, "items");
    if (raw_items.empty()) {
      raw_items = detail::ParseStringArray(root, "variables");
    }
    if (const auto scope_one = detail::OptStr(root, "scope"); scope_one.has_value()) {
      raw_items.push_back(*scope_one);
    }
    const bool recursive = detail::OptBool(root, "recursive").value_or(cmd == "add_scope");

    std::vector<std::string> resolved;
    std::string next_ui_json;
    {
      const std::scoped_lock lk(mu_);
      std::unordered_set<std::string> seen;
      auto push_sig = [&](const std::string& p) {
        if (seen.insert(p).second) {
          resolved.push_back(p);
        }
      };
      for (const auto& entry : raw_items) {
        if (design_.FindSignal(entry).has_value() || wavedb_.FindSignal(entry).has_value()) {
          push_sig(entry);
          continue;
        }
        const std::string prefix = entry + ".";
        for (const auto& s : design_.signals) {
          if (s.full_path == entry) {
            push_sig(s.full_path);
          } else if (s.full_path.starts_with(prefix)) {
            if (recursive || s.full_path.find('.', prefix.size()) == std::string::npos) {
              push_sig(s.full_path);
            }
          }
        }
      }
      if (!resolved.empty()) {
        (void)ui_.Apply(CmdAddSignals{resolved});
        PublishMailboxStateUnlocked();
        next_ui_json = ui_.Snapshot().ToJson();
      }
    }
    if (!next_ui_json.empty()) {
      PublishEvent("ui_state", std::move(next_ui_json));
    }
    yyjson_mut_doc* out = yyjson_mut_doc_new(nullptr);
    yyjson_mut_val* r = yyjson_mut_obj(out);
    yyjson_mut_doc_set_root(out, r);
    AddStr(out, r, "type", "response");
    AddStr(out, r, "command", "add_items");
    yyjson_mut_val* ids = yyjson_mut_arr(out);
    for (const auto& id : resolved) {
      PushStr(out, ids, id);
    }
    yyjson_mut_obj_add_val(out, r, "ids", ids);
    return finish(detail::WriteMut(out));
  }

  if (cmd == "remove_items") {
    const std::vector<std::string> ids = detail::ParseStringArray(root, "ids");
    std::string next_ui_json;
    {
      const std::scoped_lock lk(mu_);
      (void)ui_.Apply(CmdRemoveSignals{ids});
      PublishMailboxStateUnlocked();
      next_ui_json = ui_.Snapshot().ToJson();
    }
    PublishEvent("ui_state", std::move(next_ui_json));
    return finish(R"({"type":"response","command":"remove_items","ok":true})");
  }

  if (cmd == "set_item_color") {
    const auto id = detail::OptStr(root, "id");
    const auto color = detail::OptStr(root, "color").value_or("default");
    if (!id.has_value() || id->empty()) {
      return finish(std::unexpected(
          Error::Make(ErrorCode::kInvalidOption, "WCP set_item_color: missing id")));
    }
    yyjson_mut_doc* ev = yyjson_mut_doc_new(nullptr);
    yyjson_mut_val* er = yyjson_mut_obj(ev);
    yyjson_mut_doc_set_root(ev, er);
    AddStr(ev, er, "signal", *id);
    AddStr(ev, er, "color", color);
    PublishEvent("wcp_signal_color", detail::WriteMut(ev));

    yyjson_mut_doc* out = yyjson_mut_doc_new(nullptr);
    yyjson_mut_val* r = yyjson_mut_obj(out);
    yyjson_mut_doc_set_root(out, r);
    AddStr(out, r, "type", "response");
    AddStr(out, r, "command", "set_item_color");
    AddStr(out, r, "id", *id);
    AddStr(out, r, "color", color);
    return finish(detail::WriteMut(out));
  }

  if (cmd == "cursor_set" || cmd == "set_cursor" || cmd == "goto_cursor") {
    const auto ts = detail::OptU64(root, "timestamp");
    const auto c2 = detail::OptU64(root, "secondary");
    std::string next_ui_json;
    uint64_t applied_ts = 0;
    {
      const std::scoped_lock lk(mu_);
      const UiState st = ui_.Snapshot();
      const uint64_t max_t = std::max<uint64_t>(1, last_run_.end_time);
      applied_ts = ts.value_or(st.viewport.cursor_primary.value_or(0));
      applied_ts = std::min(applied_ts, max_t);
      uint64_t t_start = st.viewport.t_start;
      uint64_t t_end = std::max(t_start + 1, st.viewport.t_end);
      if (applied_ts < t_start || applied_ts > t_end) {
        const uint64_t span = std::max<uint64_t>(10, t_end - t_start);
        t_start = applied_ts > span / 2 ? applied_ts - span / 2 : 0;
        t_end = std::min(max_t, t_start + span);
        if (t_end <= t_start) {
          t_end = max_t;
        }
      }
      const std::optional<uint64_t> next_c2 = c2.has_value()
                                                  ? std::optional<uint64_t>(std::min(*c2, max_t))
                                                  : st.viewport.cursor_secondary;
      (void)ui_.Apply(CmdFocusTime{t_start, t_end, applied_ts, next_c2});
      PublishMailboxStateUnlocked();
      next_ui_json = ui_.Snapshot().ToJson();
    }
    PublishEvent("ui_state", std::move(next_ui_json));
    return finish(
        fmt::format(R"({{"type":"response","command":"{}","timestamp":{}}})", cmd, applied_ts));
  }

  if (cmd == "set_viewport_to" || cmd == "focus_range" || cmd == "zoom_to_fit") {
    const auto req_ts = detail::OptU64(root, "timestamp");
    const auto req_start = detail::OptU64(root, "start");
    const auto req_end = detail::OptU64(root, "end");
    std::string next_ui_json;
    uint64_t applied_start = 0;
    uint64_t applied_end = 1;
    {
      const std::scoped_lock lk(mu_);
      const UiState st = ui_.Snapshot();
      const uint64_t max_t = std::max<uint64_t>(1, last_run_.end_time);
      if (cmd == "zoom_to_fit") {
        applied_start = 0;
        applied_end = max_t;
      } else if (req_start.has_value() && req_end.has_value()) {
        applied_start = std::min(*req_start, max_t);
        applied_end = std::max(applied_start + 1, std::min(*req_end, max_t));
      } else {
        const uint64_t center = std::min(req_ts.value_or(0), max_t);
        const uint64_t span = std::max<uint64_t>(10, st.viewport.t_end - st.viewport.t_start);
        applied_start = center > span / 2 ? center - span / 2 : 0;
        applied_end = std::min(max_t, applied_start + span);
      }
      (void)ui_.Apply(CmdFocusTime{applied_start, applied_end, st.viewport.cursor_primary,
                                   st.viewport.cursor_secondary});
      PublishMailboxStateUnlocked();
      next_ui_json = ui_.Snapshot().ToJson();
    }
    PublishEvent("ui_state", std::move(next_ui_json));
    return finish(fmt::format(R"({{"type":"response","command":"{}","start":{},"end":{}}})", cmd,
                              applied_start, applied_end));
  }

  if (cmd == "load") {
    const auto source = detail::OptStr(root, "source");
    if (!source.has_value() || source->empty()) {
      return finish(
          std::unexpected(Error::Make(ErrorCode::kInvalidOption, "WCP load: missing 'source'")));
    }
    if (auto st = LoadFile(std::filesystem::path(*source)); !st.has_value()) {
      return finish(std::unexpected(st.error()));
    }
    const std::scoped_lock lk(mu_);
    yyjson_mut_doc* out = yyjson_mut_doc_new(nullptr);
    yyjson_mut_val* r = yyjson_mut_obj(out);
    yyjson_mut_doc_set_root(out, r);
    AddStr(out, r, "type", "event");
    AddStr(out, r, "event", "waveforms_loaded");
    AddStr(out, r, "source", *source);
    yyjson_mut_obj_add_uint(out, r, "end_time", last_run_.end_time);
    yyjson_mut_obj_add_uint(out, r, "signal_count", design_.signals.size());
    return finish(detail::WriteMut(out));
  }

  if (cmd == "reload") {
    if (auto st = ReloadWorkspace(); !st.has_value()) {
      return finish(std::unexpected(st.error()));
    }
    const std::scoped_lock lk(mu_);
    yyjson_mut_doc* out = yyjson_mut_doc_new(nullptr);
    yyjson_mut_val* r = yyjson_mut_obj(out);
    yyjson_mut_doc_set_root(out, r);
    AddStr(out, r, "type", "event");
    AddStr(out, r, "event", "waveforms_loaded");
    AddStr(out, r, "source", source_path_);
    yyjson_mut_obj_add_uint(out, r, "end_time", last_run_.end_time);
    yyjson_mut_obj_add_uint(out, r, "signal_count", design_.signals.size());
    return finish(detail::WriteMut(out));
  }

  return finish(std::unexpected(
      Error::Make(ErrorCode::kInvalidOption, fmt::format("WCP: unsupported command '{}'", cmd))));
}

Result<std::string> StudioController::TraceActiveLoadsJson(std::string_view signal_path,
                                                           uint64_t query_time) {
  const std::scoped_lock lk(mu_);
  const auto src_id = design_.FindSignal(signal_path);
  if (!src_id.has_value()) {
    return std::unexpected(
        Error::Make(ErrorCode::kInvalidOption,
                    fmt::format("trace_active_loads: unknown signal '{}'", signal_path)));
  }

  const auto src_val = wavedb_.ValueAtPath(signal_path, query_time);

  yyjson_mut_doc* doc = yyjson_mut_doc_new(nullptr);
  yyjson_mut_val* root = yyjson_mut_obj(doc);
  yyjson_mut_doc_set_root(doc, root);
  AddStr(doc, root, "schema", "svpp.loads/1");
  AddStr(doc, root, "signal", signal_path);
  yyjson_mut_obj_add_uint(doc, root, "query_time", query_time);
  AddStr(doc, root, "source_value",
         src_val.has_value() ? src_val->value.FormatCompactSv() : "1'bx");

  yyjson_mut_val* loads_arr = yyjson_mut_arr(doc);
  std::unordered_set<std::string> emitted_keys;

  for (const auto& proc : design_.processes) {
    bool reads_target = ContainsSignalId(proc.read_signals, *src_id);
    if (!reads_target) {
      for (const auto& sens : proc.sensitivity) {
        if (sens.signal == *src_id) {
          reads_target = true;
          break;
        }
      }
    }
    if (!reads_target) {
      continue;
    }

    const std::string proc_loc = FormatSourceLoc(design_, proc.loc);
    const std::string_view pkind = ProcessKindName(proc.kind);
    for (const SignalId w_id : proc.write_signals) {
      if (!w_id.IsValid() || w_id.raw >= design_.signals.size()) {
        continue;
      }
      const auto& wsig = design_.signals[w_id.raw];
      const std::string dedup = fmt::format("{}@{}", wsig.full_path, proc_loc);
      if (!emitted_keys.insert(dedup).second) {
        continue;
      }

      yyjson_mut_val* entry = yyjson_mut_obj(doc);
      AddStr(doc, entry, "signal", wsig.full_path);
      yyjson_mut_obj_add_uint(doc, entry, "width", wsig.width);
      AddStr(doc, entry, "process_kind", pkind);
      const std::string loc = !proc_loc.empty() ? proc_loc : FormatSourceLoc(design_, wsig.loc);
      AddStr(doc, entry, "source_loc", loc);
      yyjson_mut_obj_add_bool(doc, entry, "self_feedback", w_id == *src_id);

      if (const auto wv = wavedb_.ValueAtPath(wsig.full_path, query_time); wv.has_value()) {
        AddStr(doc, entry, "value", wv->value.FormatCompactSv());
        yyjson_mut_obj_add_bool(doc, entry, "has_x", wv->value.HasX());
        yyjson_mut_obj_add_bool(doc, entry, "has_z", wv->value.HasZ());
        yyjson_mut_obj_add_uint(doc, entry, "last_change_time", wv->time);
      } else {
        AddStr(doc, entry, "value", "1'bx");
        yyjson_mut_obj_add_bool(doc, entry, "has_x", true);
        yyjson_mut_obj_add_bool(doc, entry, "has_z", false);
        yyjson_mut_obj_add_uint(doc, entry, "last_change_time", 0);
      }
      yyjson_mut_arr_add_val(loads_arr, entry);
    }
  }

  if (yyjson_mut_arr_size(loads_arr) == 0u && !source_index_.Empty()) {
    const CodeTraceResult static_loads =
        source_index_.TraceSymbol("loads", signal_path, "", 0u, wavedb_, query_time);
    for (const CodeTraceHit& h : static_loads.hits) {
      const std::string target = h.target_signal.empty() ? h.signal : h.target_signal;
      const std::string loc = fmt::format("{}:{}", h.file, h.line);
      const std::string dedup = fmt::format("{}@{}", target, loc);
      if (!emitted_keys.insert(dedup).second) {
        continue;
      }
      yyjson_mut_val* entry = yyjson_mut_obj(doc);
      AddStr(doc, entry, "signal", target);
      uint32_t width = 1u;
      if (const auto wsig_id = design_.FindSignal(target);
          wsig_id.has_value() && wsig_id->raw < design_.signals.size()) {
        width = design_.signals[wsig_id->raw].width;
      }
      yyjson_mut_obj_add_uint(doc, entry, "width", width);
      AddStr(doc, entry, "process_kind", h.process_kind);
      AddStr(doc, entry, "source_loc", loc);
      yyjson_mut_obj_add_bool(doc, entry, "self_feedback", target == signal_path);
      AddStr(doc, entry, "value", h.value.empty() ? "1'bx" : h.value);
      yyjson_mut_obj_add_bool(doc, entry, "has_x", h.has_x);
      yyjson_mut_obj_add_bool(doc, entry, "has_z", h.has_z);
      yyjson_mut_obj_add_uint(doc, entry, "last_change_time", h.last_change_time);
      yyjson_mut_arr_add_val(loads_arr, entry);
    }
  }

  yyjson_mut_obj_add_val(doc, root, "loads", loads_arr);
  yyjson_mut_obj_add_uint(doc, root, "count", yyjson_mut_arr_size(loads_arr));
  return detail::WriteMut(doc);
}

}  // namespace svpp::studio
