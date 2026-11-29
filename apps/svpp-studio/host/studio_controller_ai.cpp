#include <fmt/format.h>
#include <yyjson.h>

#include <algorithm>
#include <cstdlib>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "copilot_tools.hpp"
#include "studio_controller.hpp"
#include "studio_controller_internal.hpp"

namespace svpp::studio {

void StudioController::CancelActiveOllamaJobLocked() {
  if (active_cancel_ != nullptr) {
    active_cancel_->store(true, std::memory_order_release);
  }
}

ai::ChatThread& StudioController::EnsureActiveThreadLocked() {
  if (!active_thread_id_.empty()) {
    for (ai::ChatThread& th : threads_) {
      if (th.id == active_thread_id_) {
        th.EnsureSystemPrefix();
        return th;
      }
    }
  }
  if (!threads_.empty()) {
    active_thread_id_ = threads_.front().id;
    threads_.front().EnsureSystemPrefix();
    return threads_.front();
  }
  ++thread_seq_;
  ai::ChatThread th;
  th.id = fmt::format("thread-{}", thread_seq_);
  th.title = "New Chat";
  th.created_at_ms = detail::NowEpochMs();
  th.updated_at_ms = th.created_at_ms;
  th.custom_instructions = copilot_settings_.custom_instructions;
  th.keep_alive = copilot_settings_.keep_alive;
  th.EnsureSystemPrefix();
  active_thread_id_ = th.id;
  threads_.push_back(std::move(th));
  return threads_.back();
}

ai::ChatThread* StudioController::FindThreadLocked(std::string_view id) {
  for (ai::ChatThread& th : threads_) {
    if (th.id == id) {
      return &th;
    }
  }
  return nullptr;
}

CachedOllamaStatus StudioController::ProbeOllamaStatus(bool force_refresh) {
  ai::OllamaEndpoint ep;
  {
    const std::scoped_lock lk(mu_);
    ep = ollama_endpoint_;
  }
  std::optional<std::string> prev_selected;
  {
    const std::scoped_lock ai_lk(ai_mu_);
    prev_selected = copilot_settings_.selected_model;
    if (!force_refresh && ollama_status_.checked) {
      return ollama_status_;
    }
  }

  // Probe network reachability + `/api/tags` + `/api/ps` completely off-lock with a short
  // loopback timeout so offline / no-Ollama mode never blocks or hangs startup.
  const ai::AiCompanion companion(ep);
  const uint32_t probe_ms = std::min<uint32_t>(500u, std::max<uint32_t>(150u, ep.timeout_ms));
  const ai::OllamaHealth h = companion.CheckHealth(probe_ms);

  CachedOllamaStatus st;
  st.checked = true;
  st.reachable = h.reachable;
  st.host = h.host;
  st.port = h.port;
  st.url = fmt::format("http://{}:{}", h.host, h.port);
  st.models = h.models;
  st.model_infos = h.model_infos;
  st.fast_model = h.fast_model;
  st.coder_model = h.coder_model;
  st.selected_model = std::move(prev_selected);
  st.error = h.error;
  st.checked_at_ms = detail::NowEpochMs();

  {
    const std::scoped_lock ai_lk(ai_mu_);
    ollama_status_ = st;
  }
  PublishEvent("ollama_status", detail::SerializeOllamaStatusJson(st));
  return st;
}

StudioController::OllamaExecutionResult StudioController::ExecuteOllamaJob(
    const OllamaRunParams& params, const std::string& job_id,
    const std::shared_ptr<std::atomic<bool>>& cancel_token) {
  ai::OllamaEndpoint ep;
  std::string dynamic_context;
  ai::IntentClassification classification;
  std::optional<wavedb::EvidencePacket> pre_pkt;
  std::string question;
  std::string headline;
  std::vector<std::string> citations;
  std::optional<std::string> updated_ui_json;
  std::string debug_target_sig;
  uint64_t debug_time = 0;

  // Phase 1: Snapshot dynamic workspace state & classify intent (under `mu_`).
  // Dynamic state is attached ONLY to the trailing `user` message turn — NEVER `messages[0]`!
  {
    const std::scoped_lock lk(mu_);
    ep = ollama_endpoint_;
    const UiState st = ui_.Snapshot();
    const uint64_t c1 =
        params.time.value_or(st.viewport.cursor_primary.value_or(last_run_.end_time));
    debug_time = c1;

    ai::PromptContext ctx;
    ctx.known_signals.reserve(design_.signals.size());
    for (const ir::SimSignal& s : design_.signals) {
      ctx.known_signals.push_back(s.full_path);
    }
    const query::TraceIndex idx(wavedb_);
    const auto first_x = idx.FindFirstX("*");
    ctx.has_active_x = first_x.has_value();
    ctx.has_assertion_failure = last_run_.assertions_failed > 0u;
    ctx.explicit_evidence_requested = params.explicit_evidence || (params.mode == "diagnose");

    if (params.mode == "diagnose") {
      std::string sig = params.signal;
      if (sig.empty() && first_x.has_value()) {
        sig = first_x->path;
      }
      debug_target_sig = sig;
      classification = ai::IntentClassification{
          .intent = sig.empty() ? ai::PromptIntent::kSignalDebug : ai::PromptIntent::kXOriginDebug,
          .attach_evidence = true,
          .mentioned_signal = sig.empty() ? std::nullopt : std::optional<std::string>(sig),
          .reason = "explicit diagnose action",
      };
      pre_pkt = sig.empty() ? wavedb_.InspectState(c1, "*") : wavedb_.FindXOrigin(sig, c1);
      headline = sig.empty() ? "Diagnosis (workspace)" : fmt::format("Diagnosis ({})", sig);
      question = params.question.empty()
                     ? "Identify the root cause and cite exact file:line locations."
                     : params.question;
    } else {
      question = params.question.empty() ? "Hello" : params.question;
      classification = ai::ClassifyPromptIntent(question, ctx);
      debug_target_sig =
          !params.signal.empty()
              ? params.signal
              : classification.mentioned_signal.value_or(first_x.has_value() ? first_x->path : "");
      if (classification.attach_evidence) {
        if (classification.intent == ai::PromptIntent::kDriverConeDebug &&
            !debug_target_sig.empty()) {
          headline = fmt::format("Copilot ({} cone)", debug_target_sig);
        } else if (!debug_target_sig.empty()) {
          headline = fmt::format("Copilot ({})", debug_target_sig);
        } else {
          headline = "Copilot (inspect_state)";
        }
      } else {
        headline = (classification.intent == ai::PromptIntent::kGeneralSv)
                       ? "Copilot (SystemVerilog)"
                       : "Copilot";
      }
    }

    // Build compact trailing user-turn context block (strictly kept out of system prompt!).
    std::string mentions_str;
    for (size_t i = 0; i < params.mentions.size(); ++i) {
      if (i > 0u) {
        mentions_str.append(", ");
      }
      mentions_str.append(params.mentions[i]);
    }
    dynamic_context = fmt::format("design={} file={} signals={} end_time={} C1={}", title_,
                                  source_path_, design_.signals.size(), last_run_.end_time, c1);
    if (st.viewport.cursor_secondary.has_value()) {
      dynamic_context.append(fmt::format(" C2={}", *st.viewport.cursor_secondary));
    }
    if (!params.signal.empty()) {
      dynamic_context.append(fmt::format(" selected_signal={}", params.signal));
    }
    if (!mentions_str.empty()) {
      dynamic_context.append(fmt::format(" mentions=[{}]", mentions_str));
    }

    if (pre_pkt.has_value()) {
      query::SyncUiFromEvidence(ui_, *pre_pkt);
      if (pre_pkt->x_origin_loc.has_value() && !pre_pkt->x_origin_loc->empty()) {
        const size_t colon = pre_pkt->x_origin_loc->rfind(':');
        if (colon != std::string::npos) {
          focused_source_ = SourceFocus{
              .file = pre_pkt->x_origin_loc->substr(0, colon),
              .line = static_cast<uint32_t>(
                  std::strtoul(pre_pkt->x_origin_loc->c_str() + colon + 1, nullptr, 10)),
          };
        }
      }
      const std::string ev_json = pre_pkt->ToJson(3500u);
      last_evidence_json_ = ev_json;
      citations = detail::ExtractCitations(*pre_pkt);
      dynamic_context.append(fmt::format("\nEvidence:\n{}", ev_json));
      PublishMailboxStateUnlocked();
      updated_ui_json = ui_.Snapshot().ToJson();
    }
  }

  if (updated_ui_json.has_value()) {
    PublishEvent("ui_state", std::move(*updated_ui_json));
  }

  // Snapshot thread + settings under `ai_mu_`.
  ai::ChatThread working_thread;
  std::string copilot_mode;
  std::string explicit_model;
  {
    const std::scoped_lock ai_lk(ai_mu_);
    ai::ChatThread* th =
        params.thread_id.empty() ? &EnsureActiveThreadLocked() : FindThreadLocked(params.thread_id);
    if (th == nullptr) {
      th = &EnsureActiveThreadLocked();
    }
    if (th->turn_count == 0u && th->title == "New Chat") {
      th->title = detail::TruncateTitle(question);
    }
    th->keep_alive = copilot_settings_.keep_alive;
    th->EnsureSystemPrefix();
    th->AppendUserTurn(question, dynamic_context);
    th->updated_at_ms = detail::NowEpochMs();
    ai::ChatUiMessage user_msg;
    user_msg.id = fmt::format("u-{}", detail::NowEpochMs());
    user_msg.role = "user";
    user_msg.headline = "You";
    user_msg.detail = question;
    th->ui_messages.push_back(std::move(user_msg));
    working_thread = *th;
    copilot_mode = params.copilot_mode.empty() ? copilot_settings_.mode : params.copilot_mode;
    if (!params.model.empty()) {
      explicit_model = params.model;
    } else if (copilot_settings_.selected_model.has_value()) {
      explicit_model = *copilot_settings_.selected_model;
    }
  }

  const std::string thread_id = working_thread.id;
  const std::string intent_name(ai::PromptIntentName(classification.intent));
  {
    OllamaJobSnapshot snap;
    {
      const std::scoped_lock ai_lk(ai_mu_);
      if (active_job_.job_id == job_id) {
        active_job_.thread_id = thread_id;
        active_job_.intent = intent_name;
        active_job_.attach_evidence = pre_pkt.has_value();
        active_job_.headline = headline;
        active_job_.citations = citations;
        active_job_.updated_at_ms = detail::NowEpochMs();
        snap = active_job_;
      }
    }
    if (!snap.job_id.empty()) {
      PublishEvent("ollama_job", detail::SerializeOllamaJobJson(snap));
    }
  }

  // Phase 2: Resolve model & run multi-turn `/api/chat` agent loop OFF locks!
  const ai::OllamaClient client(ep);
  std::string resolved_model = explicit_model;
  std::vector<ai::OllamaModelInfo> discovered_infos;
  std::vector<std::string> discovered_models;
  bool discovery_ok = false;

  const uint32_t disc_timeout_ms =
      std::min<uint32_t>(800u, std::max<uint32_t>(150u, ep.timeout_ms));
  if (auto infos_res = client.ListModelInfos(cancel_token.get(), disc_timeout_ms);
      infos_res.has_value()) {
    discovery_ok = true;
    discovered_infos = std::move(*infos_res);
    discovered_models.reserve(discovered_infos.size());
    for (const ai::OllamaModelInfo& mi : discovered_infos) {
      discovered_models.push_back(mi.name);
    }
    if (resolved_model.empty() && !discovered_models.empty()) {
      const ai::ModelRouter router;
      const ai::ModelRole role =
          classification.attach_evidence ? ai::ModelRole::kCoder : ai::ModelRole::kFast;
      if (auto sel = router.ResolveFromInstalled(discovered_models, role); sel.has_value()) {
        resolved_model = sel->resolved;
      } else {
        resolved_model = discovered_models.front();
      }
    }
  }

  std::string streamed_text;
  ai::AgentTurnCallbacks cbs;
  cbs.on_token = [&](std::string_view chunk) {
    streamed_text.append(chunk);
    size_t acc_len = 0;
    {
      const std::scoped_lock ai_lk(ai_mu_);
      if (active_job_.job_id == job_id) {
        active_job_.partial_text.append(chunk);
        active_job_.updated_at_ms = detail::NowEpochMs();
        acc_len = active_job_.partial_text.size();
      }
    }
    const std::string payload = detail::SerializeTokenEventJson(job_id, thread_id, chunk, acc_len);
    PublishEvent("copilot_token", payload);
    PublishEvent("ollama_chunk", payload);
  };
  cbs.on_tool_start = [&](const ai::ToolCallEvent& ev) {
    PublishEvent("copilot_tool_start", detail::SerializeToolStartJson(job_id, thread_id, ev));
  };
  cbs.on_tool_done = [&](const ai::ToolDoneEvent& ev) {
    {
      const std::scoped_lock ai_lk(ai_mu_);
      if (active_job_.job_id == job_id) {
        ai::ChatUiToolRecord rec;
        rec.call_id = ev.call_id;
        rec.tool_name = ev.tool_name;
        rec.ok = ev.result.ok;
        rec.summary = ev.result.summary;
        rec.output_json = ev.result.output_json;
        rec.evidence_json = ev.result.evidence_json;
        rec.proposed_decision = ev.result.proposed_decision;
        active_job_.tool_calls.push_back(std::move(rec));
        active_job_.updated_at_ms = detail::NowEpochMs();
      }
    }
    PublishEvent("copilot_tool_done", detail::SerializeToolDoneJson(job_id, thread_id, ev));
  };

  auto tool_exec = [&](const ai::ChatToolCall& tc) -> ai::ToolExecutionResult {
    return ExecuteCopilotTool(tc, copilot_mode);
  };

  Result<ai::AgentTurnResult> turn_res =
      (!discovery_ok)
          ? std::unexpected(Error::Make(
                ErrorCode::kIo,
                fmt::format("failed to connect to local Ollama at {}:{}", ep.host, ep.port)))
          : ai::RunAgentTurn(client, working_thread, resolved_model, GetCopilotToolSpecs(),
                             tool_exec, cbs, cancel_token.get());

  OllamaExecutionResult out;
  out.job_id = job_id;
  out.thread_id = thread_id;
  out.intent = intent_name;
  out.used_evidence = pre_pkt.has_value();
  out.headline = headline;
  out.citations = citations;

  const bool was_cancelled =
      (cancel_token != nullptr && cancel_token->load(std::memory_order_acquire)) ||
      (turn_res.has_value() && turn_res->cancelled);

  if (was_cancelled) {
    out.status = "cancelled";
    out.cancelled = true;
    out.model = "cancelled";
    out.detail = streamed_text.empty() ? "Ollama request cancelled."
                                       : fmt::format("{}\n\n[cancelled]", streamed_text);
  } else if (turn_res.has_value()) {
    out.status = "completed";
    out.model = turn_res->model;
    out.detail = turn_res->content;
    out.metrics = turn_res->metrics;
    out.tool_calls = turn_res->tool_records;
    out.tools_fallback_used = turn_res->tools_fallback_used;
    if (turn_res->used_evidence) {
      out.used_evidence = true;
    }
    for (const std::string& cit : turn_res->citations) {
      if (std::ranges::find(out.citations, cit) == out.citations.end()) {
        out.citations.push_back(cit);
      }
    }

    // If this was a debug query and the model answered directly without invoking a tool
    // (e.g., non-tool model or minimal mock server), attach deterministic evidence & citations.
    if (classification.attach_evidence && !out.used_evidence && !pre_pkt.has_value()) {
      std::optional<std::string> ev_ui_json;
      {
        const std::scoped_lock lk(mu_);
        wavedb::EvidencePacket fb_pkt;
        if (classification.intent == ai::PromptIntent::kDriverConeDebug &&
            !debug_target_sig.empty()) {
          fb_pkt = wavedb_.ActiveDriverCone(debug_target_sig, debug_time, 6u);
        } else if (!debug_target_sig.empty()) {
          fb_pkt = wavedb_.FindXOrigin(debug_target_sig, debug_time);
        } else {
          fb_pkt = wavedb_.InspectState(debug_time, "*");
        }
        query::SyncUiFromEvidence(ui_, fb_pkt);
        last_evidence_json_ = fb_pkt.ToJson(3500u);
        for (const std::string& cit : detail::ExtractCitations(fb_pkt)) {
          if (std::ranges::find(out.citations, cit) == out.citations.end()) {
            out.citations.push_back(cit);
          }
        }
        out.used_evidence = true;
        PublishMailboxStateUnlocked();
        ev_ui_json = ui_.Snapshot().ToJson();
      }
      if (ev_ui_json.has_value()) {
        PublishEvent("ui_state", std::move(*ev_ui_json));
      }
    }

    // Persist updated thread & opportunistic Ollama reachability snapshot.
    CachedOllamaStatus next_st;
    {
      const std::scoped_lock ai_lk(ai_mu_);
      if (ai::ChatThread* th = FindThreadLocked(thread_id); th != nullptr) {
        th->messages = std::move(working_thread.messages);
        th->last_metrics = out.metrics;
        th->prev_estimated_tokens = working_thread.prev_estimated_tokens;
        th->turn_count = working_thread.turn_count;
        th->updated_at_ms = detail::NowEpochMs();
        th->ui_messages.push_back(ai::ChatUiMessage{
            .id = fmt::format("a-{}", job_id),
            .job_id = job_id,
            .role = "assistant",
            .headline = out.headline,
            .detail = out.detail,
            .model = out.model,
            .intent = out.intent,
            .used_evidence = out.used_evidence,
            .cancelled = false,
            .citations = out.citations,
            .tool_calls = out.tool_calls,
        });
      }
      ollama_status_.checked = true;
      ollama_status_.reachable = true;
      ollama_status_.host = ep.host;
      ollama_status_.port = ep.port;
      ollama_status_.url = fmt::format("http://{}:{}", ep.host, ep.port);
      if (!discovered_models.empty()) {
        ollama_status_.models = std::move(discovered_models);
        ollama_status_.model_infos = std::move(discovered_infos);
      }
      ollama_status_.selected_model = copilot_settings_.selected_model;
      ollama_status_.error.clear();
      ollama_status_.checked_at_ms = detail::NowEpochMs();
      next_st = ollama_status_;
    }
    PublishEvent("ollama_status", detail::SerializeOllamaStatusJson(next_st));
  } else {
    out.status = "completed";
    out.error = turn_res.error().message;
    PublishEvent("copilot_error", detail::SerializeCopilotErrorJson(job_id, thread_id, out.error));

    if (classification.attach_evidence && !pre_pkt.has_value()) {
      const std::scoped_lock lk(mu_);
      pre_pkt = debug_target_sig.empty() ? wavedb_.InspectState(debug_time, "*")
                                         : wavedb_.FindXOrigin(debug_target_sig, debug_time);
      query::SyncUiFromEvidence(ui_, *pre_pkt);
      last_evidence_json_ = pre_pkt->ToJson(3500u);
      out.citations = detail::ExtractCitations(*pre_pkt);
      out.used_evidence = true;
      PublishMailboxStateUnlocked();
    }

    if (pre_pkt.has_value()) {
      out.model = "offline (evidence-only)";
      out.detail = fmt::format("Local Ollama unavailable ({}). Grounded evidence summary: {}",
                               out.error, pre_pkt->summary);
    } else {
      out.model = "offline";
      out.detail = fmt::format(
          "Local Ollama at http://{}:{} is currently unreachable ({}). "
          "SV++ Studio is a pure C++23 IEEE 1800-2023 SystemVerilog & SystemC simulator/debugger. "
          "Start Ollama locally for multi-turn Copilot agent replies, or ask about a signal / "
          "X-origin to inspect deterministic svpp.evidence/1 offline.",
          ep.host, ep.port, out.error);
    }
    CachedOllamaStatus next_st;
    {
      const std::scoped_lock ai_lk(ai_mu_);
      ollama_status_.checked = true;
      ollama_status_.reachable = false;
      ollama_status_.host = ep.host;
      ollama_status_.port = ep.port;
      ollama_status_.url = fmt::format("http://{}:{}", ep.host, ep.port);
      ollama_status_.error = out.error;
      ollama_status_.checked_at_ms = detail::NowEpochMs();
      next_st = ollama_status_;
    }
    PublishEvent("ollama_status", detail::SerializeOllamaStatusJson(next_st));
  }

  // Phase 3: Record console entry and publish terminal `copilot_done` + `ollama_job` events.
  {
    const std::scoped_lock lk(mu_);
    console_.push_back(ConsoleLine{
        .source = "ollama",
        .headline = out.headline,
        .detail = out.detail,
    });
    PublishMailboxStateUnlocked();
  }

  OllamaJobSnapshot final_snap;
  {
    const std::scoped_lock ai_lk(ai_mu_);
    if (active_job_.job_id == job_id) {
      active_job_.thread_id = out.thread_id;
      active_job_.status = out.status;
      active_job_.intent = out.intent;
      active_job_.attach_evidence = out.used_evidence;
      active_job_.model = out.model;
      active_job_.headline = out.headline;
      active_job_.detail = out.detail;
      active_job_.citations = out.citations;
      active_job_.tool_calls = out.tool_calls;
      active_job_.metrics = out.metrics;
      active_job_.tools_fallback_used = out.tools_fallback_used;
      active_job_.error = out.error;
      active_job_.cancelled = out.cancelled;
      active_job_.updated_at_ms = detail::NowEpochMs();
      if (active_cancel_ == cancel_token) {
        active_cancel_.reset();
      }
      final_snap = active_job_;
    }
  }
  if (!final_snap.job_id.empty()) {
    const std::string done_json = detail::SerializeOllamaJobJson(final_snap);
    PublishEvent("copilot_done", done_json);
    PublishEvent("ollama_job", done_json);
  }
  return out;
}

std::optional<Result<std::string>> StudioController::TryHandleAiRpc(std::string_view method,
                                                                    yyjson_val* args) {
  if (method == "check_ollama_status" || method == "list_ollama_models") {
    const bool refresh = detail::OptBool(args, "refresh").value_or(true);
    const CachedOllamaStatus st = ProbeOllamaStatus(refresh);
    return detail::SerializeOllamaStatusJson(st);
  }

  if (method == "set_ollama_model") {
    const auto req_model = detail::OptStr(args, "model");
    CachedOllamaStatus next_st;
    {
      const std::scoped_lock ai_lk(ai_mu_);
      if (req_model.has_value() && !req_model->empty()) {
        copilot_settings_.selected_model = *req_model;
        ollama_status_.selected_model = *req_model;
      } else {
        copilot_settings_.selected_model.reset();
        ollama_status_.selected_model.reset();
      }
      next_st = ollama_status_;
    }
    PublishEvent("ollama_status", detail::SerializeOllamaStatusJson(next_st));
    return detail::SerializeOllamaStatusJson(next_st);
  }

  if (method == "get_copilot_settings") {
    const std::scoped_lock ai_lk(ai_mu_);
    return detail::SerializeCopilotSettingsJson(copilot_settings_);
  }

  if (method == "set_copilot_settings") {
    const auto mode = detail::OptStr(args, "mode");
    const auto ka = detail::OptStr(args, "keep_alive");
    const auto custom = detail::OptStr(args, "custom_instructions");
    const auto sel_model = detail::OptStr(args, "selected_model");
    CopilotSettings snap;
    {
      const std::scoped_lock ai_lk(ai_mu_);
      if (mode.has_value() && (*mode == "agent" || *mode == "ask")) {
        copilot_settings_.mode = *mode;
      }
      if (ka.has_value() && !ka->empty()) {
        copilot_settings_.keep_alive = *ka;
        for (ai::ChatThread& th : threads_) {
          th.keep_alive = *ka;
        }
      }
      if (custom.has_value()) {
        copilot_settings_.custom_instructions = *custom;
        for (ai::ChatThread& th : threads_) {
          th.SetCustomInstructions(*custom);
        }
      }
      if (sel_model.has_value()) {
        if (sel_model->empty()) {
          copilot_settings_.selected_model.reset();
          ollama_status_.selected_model.reset();
        } else {
          copilot_settings_.selected_model = *sel_model;
          ollama_status_.selected_model = *sel_model;
        }
      }
      snap = copilot_settings_;
    }
    return detail::SerializeCopilotSettingsJson(snap);
  }

  if (method == "list_threads") {
    const std::scoped_lock ai_lk(ai_mu_);
    (void)EnsureActiveThreadLocked();
    return detail::SerializeThreadListJson(threads_, active_thread_id_);
  }

  if (method == "new_thread") {
    const auto title = detail::OptStr(args, "title");
    const std::scoped_lock ai_lk(ai_mu_);
    ++thread_seq_;
    ai::ChatThread th;
    th.id = fmt::format("thread-{}", thread_seq_);
    th.title = (title.has_value() && !title->empty()) ? *title : "New Chat";
    th.created_at_ms = detail::NowEpochMs();
    th.updated_at_ms = th.created_at_ms;
    th.custom_instructions = copilot_settings_.custom_instructions;
    th.keep_alive = copilot_settings_.keep_alive;
    th.EnsureSystemPrefix();
    active_thread_id_ = th.id;
    threads_.push_back(std::move(th));
    return detail::SerializeThreadDetailJson(threads_.back());
  }

  if (method == "switch_thread") {
    const auto tid = detail::OptStr(args, "thread_id");
    if (!tid.has_value() || tid->empty()) {
      return std::unexpected(Error::Make(ErrorCode::kInvalidOption, "missing 'thread_id'"));
    }
    const std::scoped_lock ai_lk(ai_mu_);
    ai::ChatThread* th = FindThreadLocked(*tid);
    if (th == nullptr) {
      return std::unexpected(
          Error::Make(ErrorCode::kInvalidOption, fmt::format("unknown thread '{}'", *tid)));
    }
    active_thread_id_ = th->id;
    return detail::SerializeThreadDetailJson(*th);
  }

  if (method == "clear_thread") {
    const auto tid = detail::OptStr(args, "thread_id");
    const std::scoped_lock ai_lk(ai_mu_);
    ai::ChatThread* th =
        (tid.has_value() && !tid->empty()) ? FindThreadLocked(*tid) : &EnsureActiveThreadLocked();
    if (th == nullptr) {
      th = &EnsureActiveThreadLocked();
    }
    th->ClearTurns();
    th->title = "New Chat";
    th->updated_at_ms = detail::NowEpochMs();
    return detail::SerializeThreadDetailJson(*th);
  }

  if (method == "compact_thread") {
    const auto tid = detail::OptStr(args, "thread_id");
    const auto req_model = detail::OptStr(args, "model");
    ai::OllamaEndpoint ep;
    {
      const std::scoped_lock lk(mu_);
      ep = ollama_endpoint_;
    }
    ai::ChatThread copy;
    std::string model;
    {
      const std::scoped_lock ai_lk(ai_mu_);
      ai::ChatThread* th =
          (tid.has_value() && !tid->empty()) ? FindThreadLocked(*tid) : &EnsureActiveThreadLocked();
      if (th == nullptr) {
        th = &EnsureActiveThreadLocked();
      }
      copy = *th;
      model = req_model.value_or(copilot_settings_.selected_model.value_or(
          ollama_status_.fast_model.value_or(ollama_status_.coder_model.value_or(
              ollama_status_.models.empty() ? std::string{} : ollama_status_.models.front()))));
    }
    const ai::OllamaClient client(ep);
    SVPP_ASSIGN_OR_RETURN(std::string summary, ai::CompactThread(client, copy, model));
    {
      const std::scoped_lock ai_lk(ai_mu_);
      if (ai::ChatThread* th = FindThreadLocked(copy.id); th != nullptr) {
        th->messages = std::move(copy.messages);
        th->compaction_count = copy.compaction_count;
        th->last_metrics = copy.last_metrics;
        th->prev_estimated_tokens = copy.prev_estimated_tokens;
        th->updated_at_ms = detail::NowEpochMs();
      }
    }
    yyjson_mut_doc* d = yyjson_mut_doc_new(nullptr);
    yyjson_mut_val* r = yyjson_mut_obj(d);
    yyjson_mut_doc_set_root(d, r);
    yyjson_mut_obj_add_strncpy(d, r, "thread_id", copy.id.data(), copy.id.size());
    yyjson_mut_obj_add_uint(d, r, "compaction_count", copy.compaction_count);
    yyjson_mut_obj_add_strncpy(d, r, "summary", summary.data(), summary.size());
    yyjson_mut_obj_add_val(d, r, "metrics", detail::BuildChatMetricsObj(d, copy.last_metrics));
    return detail::WriteMut(d);
  }

  if (method == "get_ollama_job") {
    OllamaJobSnapshot snap;
    {
      const std::scoped_lock ai_lk(ai_mu_);
      snap = active_job_;
    }
    return detail::SerializeOllamaJobJson(snap);
  }

  if (method == "cancel_ollama_job") {
    const auto req_id = detail::OptStr(args, "job_id");
    bool cancelled = false;
    std::string job_id;
    std::string status = "idle";
    {
      const std::scoped_lock ai_lk(ai_mu_);
      const bool match = !req_id.has_value() || req_id->empty() || (*req_id == active_job_.job_id);
      if (match && active_job_.status == "running" && active_cancel_ != nullptr) {
        active_cancel_->store(true, std::memory_order_release);
        cancelled = true;
      }
      job_id = active_job_.job_id;
      status = active_job_.status;
    }
    yyjson_mut_doc* d = yyjson_mut_doc_new(nullptr);
    yyjson_mut_val* r = yyjson_mut_obj(d);
    yyjson_mut_doc_set_root(d, r);
    yyjson_mut_obj_add_bool(d, r, "cancelled", cancelled);
    yyjson_mut_obj_add_strncpy(d, r, "job_id", job_id.data(), job_id.size());
    yyjson_mut_obj_add_strncpy(d, r, "status", status.data(), status.size());
    return detail::WriteMut(d);
  }

  if (method == "start_ollama_job") {
    OllamaRunParams params;
    params.mode = detail::OptStr(args, "mode").value_or("ask");
    params.copilot_mode = detail::OptStr(args, "copilotMode").value_or("");
    params.model = detail::OptStr(args, "model").value_or("");
    params.thread_id = detail::OptStr(args, "threadId").value_or("");
    params.question = detail::OptStr(args, "question").value_or("");
    params.signal = detail::OptStr(args, "signal").value_or("");
    params.time = detail::OptU64(args, "time");
    params.mentions = detail::ParseStringArray(args, "mentions");
    params.explicit_evidence = detail::OptBool(args, "includeEvidence").value_or(false);

    {
      const std::scoped_lock ai_lk(ai_mu_);
      CancelActiveOllamaJobLocked();
    }
    const std::scoped_lock join_lk(ai_join_mu_);
    if (ai_worker_.joinable()) {
      ai_worker_.join();
    }

    auto token = std::make_shared<std::atomic<bool>>(false);
    OllamaJobSnapshot initial;
    {
      const std::scoped_lock ai_lk(ai_mu_);
      const ai::ChatThread& th = EnsureActiveThreadLocked();
      ++job_seq_;
      initial.job_id = fmt::format("ai-{}", job_seq_);
      initial.thread_id = params.thread_id.empty() ? th.id : params.thread_id;
      initial.status = "running";
      initial.mode = params.mode;
      initial.intent = (params.mode == "diagnose") ? "x_origin_debug" : "pending";
      initial.attach_evidence = (params.mode == "diagnose") || params.explicit_evidence;
      initial.headline = (params.mode == "diagnose") ? "Diagnosing with Copilot…" : "Thinking…";
      initial.updated_at_ms = detail::NowEpochMs();
      active_job_ = initial;
      active_cancel_ = token;
    }
    PublishEvent("ollama_job", detail::SerializeOllamaJobJson(initial));

    const std::string job_id = initial.job_id;
    ai_worker_ =
        std::thread([this, params = std::move(params), job_id, token = std::move(token)]() {
          (void)ExecuteOllamaJob(params, job_id, token);
        });
    return detail::SerializeOllamaJobJson(initial);
  }

  if (method == "ask_ollama" || method == "diagnose_ollama") {
    OllamaRunParams params;
    params.mode = (method == "diagnose_ollama") ? "diagnose" : "ask";
    params.copilot_mode = detail::OptStr(args, "copilotMode").value_or("");
    params.model = detail::OptStr(args, "model").value_or("");
    params.thread_id = detail::OptStr(args, "threadId").value_or("");
    params.question = detail::OptStr(args, "question").value_or("");
    params.signal = detail::OptStr(args, "signal").value_or("");
    params.time = detail::OptU64(args, "time");
    params.mentions = detail::ParseStringArray(args, "mentions");
    params.explicit_evidence = detail::OptBool(args, "includeEvidence").value_or(false);

    auto token = std::make_shared<std::atomic<bool>>(false);
    std::string job_id;
    {
      const std::scoped_lock ai_lk(ai_mu_);
      const ai::ChatThread& th = EnsureActiveThreadLocked();
      ++job_seq_;
      job_id = fmt::format("ai-{}", job_seq_);
      active_job_ = OllamaJobSnapshot{
          .job_id = job_id,
          .thread_id = params.thread_id.empty() ? th.id : params.thread_id,
          .status = "running",
          .mode = params.mode,
          .intent = (params.mode == "diagnose") ? "x_origin_debug" : "pending",
          .attach_evidence = (params.mode == "diagnose") || params.explicit_evidence,
          .model = "",
          .headline = "Thinking…",
          .detail = "",
          .partial_text = "",
          .citations = {},
          .tool_calls = {},
          .metrics = {},
          .tools_fallback_used = false,
          .error = "",
          .cancelled = false,
          .updated_at_ms = detail::NowEpochMs(),
      };
      active_cancel_ = token;
    }

    const OllamaExecutionResult exec = ExecuteOllamaJob(params, job_id, token);

    std::string ws_json;
    {
      const std::scoped_lock lk(mu_);
      ws_json = BuildWorkspaceSummaryJsonUnlocked();
    }

    yyjson_mut_doc* d = yyjson_mut_doc_new(nullptr);
    yyjson_mut_val* r = yyjson_mut_obj(d);
    yyjson_mut_doc_set_root(d, r);
    yyjson_mut_obj_add_strncpy(d, r, "job_id", exec.job_id.data(), exec.job_id.size());
    yyjson_mut_obj_add_strncpy(d, r, "thread_id", exec.thread_id.data(), exec.thread_id.size());
    yyjson_mut_obj_add_strncpy(d, r, "intent", exec.intent.data(), exec.intent.size());
    yyjson_mut_obj_add_bool(d, r, "used_evidence", exec.used_evidence);
    yyjson_mut_obj_add_bool(d, r, "cancelled", exec.cancelled);
    yyjson_mut_obj_add_bool(d, r, "tools_fallback_used", exec.tools_fallback_used);
    yyjson_mut_obj_add_strncpy(d, r, "model", exec.model.data(), exec.model.size());
    yyjson_mut_obj_add_strncpy(d, r, "headline", exec.headline.data(), exec.headline.size());
    yyjson_mut_obj_add_strncpy(d, r, "detail", exec.detail.data(), exec.detail.size());
    yyjson_mut_val* cits = yyjson_mut_arr(d);
    for (const std::string& c : exec.citations) {
      yyjson_mut_arr_add_strncpy(d, cits, c.data(), c.size());
    }
    yyjson_mut_obj_add_val(d, r, "citations", cits);
    yyjson_mut_obj_add_val(d, r, "metrics", detail::BuildChatMetricsObj(d, exec.metrics));
    if (yyjson_doc* wdoc = yyjson_read(ws_json.data(), ws_json.size(), 0); wdoc != nullptr) {
      yyjson_mut_obj_add_val(d, r, "workspace", yyjson_val_mut_copy(d, yyjson_doc_get_root(wdoc)));
      yyjson_doc_free(wdoc);
    }
    return detail::WriteMut(d);
  }

  return std::nullopt;
}

}  // namespace svpp::studio
