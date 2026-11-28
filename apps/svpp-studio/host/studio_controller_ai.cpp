#include <fmt/format.h>
#include <yyjson.h>

#include <algorithm>
#include <cstdlib>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "studio_controller.hpp"
#include "studio_controller_internal.hpp"

namespace svpp::studio {

namespace {

std::vector<std::string> ExtractCitations(const wavedb::EvidencePacket& pkt) {
  std::vector<std::string> citations;
  if (pkt.x_origin_loc.has_value() && !pkt.x_origin_loc->empty()) {
    citations.push_back(*pkt.x_origin_loc);
  }
  for (const auto& node : pkt.cone) {
    if (!node.source_loc.empty() &&
        std::ranges::find(citations, node.source_loc) == citations.end()) {
      citations.push_back(node.source_loc);
    }
  }
  return citations;
}

std::string SerializeChunkEventJson(std::string_view job_id, std::string_view delta,
                                    size_t accumulated_len) {
  yyjson_mut_doc* d = yyjson_mut_doc_new(nullptr);
  yyjson_mut_val* r = yyjson_mut_obj(d);
  yyjson_mut_doc_set_root(d, r);
  yyjson_mut_obj_add_strncpy(d, r, "job_id", job_id.data(), job_id.size());
  yyjson_mut_obj_add_strncpy(d, r, "delta", delta.data(), delta.size());
  yyjson_mut_obj_add_uint(d, r, "accumulated_len", accumulated_len);
  return detail::WriteMut(d);
}

}  // namespace

void StudioController::CancelActiveOllamaJobLocked() {
  if (active_cancel_ != nullptr) {
    active_cancel_->store(true, std::memory_order_release);
  }
}

CachedOllamaStatus StudioController::ProbeOllamaStatus(bool force_refresh) {
  ai::OllamaEndpoint ep;
  {
    const std::scoped_lock lk(mu_);
    ep = ollama_endpoint_;
  }
  if (!force_refresh) {
    const std::scoped_lock ai_lk(ai_mu_);
    if (ollama_status_.checked) {
      return ollama_status_;
    }
  }

  // Probe network reachability completely off-lock so `/ui/state` is never delayed.
  const ai::AiCompanion companion(ep);
  const ai::OllamaHealth h = companion.CheckHealth(1500);

  CachedOllamaStatus st;
  st.checked = true;
  st.reachable = h.reachable;
  st.host = h.host;
  st.port = h.port;
  st.url = fmt::format("http://{}:{}", h.host, h.port);
  st.models = h.models;
  st.fast_model = h.fast_model;
  st.coder_model = h.coder_model;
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
  std::string workspace_brief;
  ai::IntentClassification classification;
  std::optional<wavedb::EvidencePacket> pkt;
  std::string question;
  std::string headline;
  std::vector<std::string> citations;
  std::optional<std::string> updated_ui_json;

  // Phase 1: Snapshot workspace + classify intent + gather evidence ONLY if relevant (under `mu_`).
  {
    const std::scoped_lock lk(mu_);
    ep = ollama_endpoint_;
    workspace_brief = fmt::format("{} ({} signals, end_time={})", title_, design_.signals.size(),
                                  last_run_.end_time);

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
      const uint64_t t = params.time.value_or(last_run_.end_time);
      std::string sig = params.signal;
      if (sig.empty() && first_x.has_value()) {
        sig = first_x->path;
      }
      classification = ai::IntentClassification{
          .intent = sig.empty() ? ai::PromptIntent::kSignalDebug : ai::PromptIntent::kXOriginDebug,
          .attach_evidence = true,
          .mentioned_signal = sig.empty() ? std::nullopt : std::optional<std::string>(sig),
          .reason = "explicit diagnose action",
      };
      pkt = sig.empty() ? wavedb_.InspectState(t, "*") : wavedb_.FindXOrigin(sig, t);
      headline = sig.empty() ? "Diagnosis (workspace)" : fmt::format("Diagnosis ({})", sig);
      question = params.question.empty()
                     ? "Identify the root cause and cite exact file:line locations."
                     : params.question;
    } else {
      question = params.question.empty() ? "Hello" : params.question;
      classification = ai::ClassifyPromptIntent(question, ctx);
      if (classification.attach_evidence) {
        const uint64_t t = params.time.value_or(
            ui_.Snapshot().viewport.cursor_primary.value_or(last_run_.end_time));
        const std::string target_sig = !params.signal.empty()
                                           ? params.signal
                                           : classification.mentioned_signal.value_or(
                                                 first_x.has_value() ? first_x->path : "");

        if (classification.intent == ai::PromptIntent::kDriverConeDebug && !target_sig.empty()) {
          pkt = wavedb_.ActiveDriverCone(target_sig, t, 6);
          headline = fmt::format("Ollama Answer ({} cone)", target_sig);
        } else if (classification.intent == ai::PromptIntent::kXOriginDebug &&
                   !target_sig.empty()) {
          pkt = wavedb_.FindXOrigin(target_sig, t);
          headline = fmt::format("Ollama Answer ({})", target_sig);
        } else if (!target_sig.empty()) {
          const auto sid = design_.FindSignal(target_sig);
          const auto tv = sid.has_value() ? wavedb_.ValueAt(*sid, t) : std::nullopt;
          if (tv.has_value() && tv->value.HasX()) {
            pkt = wavedb_.FindXOrigin(target_sig, t);
          } else {
            pkt = wavedb_.ActiveDriverCone(target_sig, t, 4);
          }
          headline = fmt::format("Ollama Answer ({})", target_sig);
        } else {
          pkt = wavedb_.InspectState(t, "*");
          headline = "Ollama Answer (inspect_state)";
        }
      } else {
        headline = (classification.intent == ai::PromptIntent::kGeneralSv)
                       ? "Ollama Assistant (SystemVerilog)"
                       : "Ollama Assistant";
      }
    }

    if (pkt.has_value()) {
      query::SyncUiFromEvidence(ui_, *pkt);
      if (pkt->x_origin_loc.has_value() && !pkt->x_origin_loc->empty()) {
        const size_t colon = pkt->x_origin_loc->rfind(':');
        if (colon != std::string::npos) {
          focused_source_ = SourceFocus{
              .file = pkt->x_origin_loc->substr(0, colon),
              .line = static_cast<uint32_t>(
                  std::strtoul(pkt->x_origin_loc->c_str() + colon + 1, nullptr, 10)),
          };
        }
      }
      last_evidence_json_ = pkt->ToJson();
      citations = ExtractCitations(*pkt);
      PublishMailboxStateUnlocked();
      updated_ui_json = ui_.Snapshot().ToJson();
    }
  }

  if (updated_ui_json.has_value()) {
    PublishEvent("ui_state", std::move(*updated_ui_json));
  }

  const std::string intent_name(ai::PromptIntentName(classification.intent));
  {
    OllamaJobSnapshot snap;
    {
      const std::scoped_lock ai_lk(ai_mu_);
      if (active_job_.job_id == job_id) {
        active_job_.intent = intent_name;
        active_job_.attach_evidence = pkt.has_value();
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

  // Phase 2: Streaming Ollama network call completely OFF `mu_` and `ai_mu_`.
  std::string streamed_text;
  auto on_chunk = [&](std::string_view chunk) {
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
    PublishEvent("ollama_chunk", SerializeChunkEventJson(job_id, chunk, acc_len));
  };

  const ai::AiCompanion companion(ep);
  Result<ai::DiagnoseResult> diag =
      pkt.has_value()
          ? companion.DiagnoseFromEvidenceStream(*pkt, question, on_chunk, cancel_token.get())
          : companion.ChatStream(question, workspace_brief, on_chunk, cancel_token.get());

  OllamaExecutionResult out;
  out.job_id = job_id;
  out.intent = intent_name;
  out.used_evidence = pkt.has_value();
  out.headline = headline;
  out.citations = std::move(citations);

  const bool was_cancelled =
      cancel_token != nullptr && cancel_token->load(std::memory_order_acquire);
  if (was_cancelled) {
    out.status = "cancelled";
    out.cancelled = true;
    out.model = "cancelled";
    out.detail = streamed_text.empty() ? "Ollama request cancelled."
                                       : fmt::format("{}\n\n[cancelled]", streamed_text);
  } else if (diag.has_value()) {
    out.status = "completed";
    out.model = diag->selection.resolved;
    out.detail = diag->analysis;
    // Update cached Ollama reachability opportunistically.
    CachedOllamaStatus next_st;
    {
      const std::scoped_lock ai_lk(ai_mu_);
      ollama_status_.checked = true;
      ollama_status_.reachable = true;
      ollama_status_.host = ep.host;
      ollama_status_.port = ep.port;
      ollama_status_.url = fmt::format("http://{}:{}", ep.host, ep.port);
      ollama_status_.models = diag->selection.available_models;
      if (diag->selection.role == ai::ModelRole::kFast) {
        ollama_status_.fast_model = diag->selection.resolved;
      } else {
        ollama_status_.coder_model = diag->selection.resolved;
      }
      ollama_status_.error.clear();
      ollama_status_.checked_at_ms = detail::NowEpochMs();
      next_st = ollama_status_;
    }
    PublishEvent("ollama_status", detail::SerializeOllamaStatusJson(next_st));
  } else {
    out.status = "completed";
    out.error = diag.error().message;
    if (pkt.has_value()) {
      out.model = "offline (evidence-only)";
      out.detail = fmt::format("Local Ollama unavailable ({}). Grounded evidence summary: {}",
                               diag.error().message, pkt->summary);
    } else {
      out.model = "offline";
      out.detail = fmt::format(
          "Local Ollama at http://{}:{} is currently unreachable ({}). "
          "SV++ Studio is a pure C++23 IEEE 1800-2023 SystemVerilog & SystemC simulator/debugger. "
          "Start Ollama locally for conversational answers, or ask about a signal/X-origin to "
          "inspect deterministic svpp.evidence/1 offline.",
          ep.host, ep.port, diag.error().message);
    }
    CachedOllamaStatus next_st;
    {
      const std::scoped_lock ai_lk(ai_mu_);
      ollama_status_.checked = true;
      ollama_status_.reachable = false;
      ollama_status_.host = ep.host;
      ollama_status_.port = ep.port;
      ollama_status_.url = fmt::format("http://{}:{}", ep.host, ep.port);
      ollama_status_.error = diag.error().message;
      ollama_status_.checked_at_ms = detail::NowEpochMs();
      next_st = ollama_status_;
    }
    PublishEvent("ollama_status", detail::SerializeOllamaStatusJson(next_st));
  }

  // Phase 3: Record console line & finalize job snapshot.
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
      active_job_.status = out.status;
      active_job_.intent = out.intent;
      active_job_.attach_evidence = out.used_evidence;
      active_job_.model = out.model;
      active_job_.headline = out.headline;
      active_job_.detail = out.detail;
      active_job_.citations = out.citations;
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
    PublishEvent("ollama_job", detail::SerializeOllamaJobJson(final_snap));
  }
  return out;
}

std::optional<Result<std::string>> StudioController::TryHandleAiRpc(std::string_view method,
                                                                    yyjson_val* args) {
  if (method == "check_ollama_status") {
    const bool refresh = detail::OptBool(args, "refresh").value_or(true);
    const CachedOllamaStatus st = ProbeOllamaStatus(refresh);
    return detail::SerializeOllamaStatusJson(st);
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
    params.question = detail::OptStr(args, "question").value_or("");
    params.signal = detail::OptStr(args, "signal").value_or("");
    params.time = detail::OptU64(args, "time");
    params.explicit_evidence = detail::OptBool(args, "includeEvidence").value_or(false);

    // Cancel any existing async worker and join it before spawning the next job.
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
      ++job_seq_;
      initial.job_id = fmt::format("ai-{}", job_seq_);
      initial.status = "running";
      initial.mode = params.mode;
      initial.intent = (params.mode == "diagnose") ? "x_origin_debug" : "pending";
      initial.attach_evidence = (params.mode == "diagnose") || params.explicit_evidence;
      initial.headline =
          (params.mode == "diagnose") ? "Diagnosing with Ollama…" : "Thinking with Ollama…";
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
    params.question = detail::OptStr(args, "question").value_or("");
    params.signal = detail::OptStr(args, "signal").value_or("");
    params.time = detail::OptU64(args, "time");
    params.explicit_evidence = detail::OptBool(args, "includeEvidence").value_or(false);

    auto token = std::make_shared<std::atomic<bool>>(false);
    std::string job_id;
    {
      const std::scoped_lock ai_lk(ai_mu_);
      ++job_seq_;
      job_id = fmt::format("ai-{}", job_seq_);
      active_job_ = OllamaJobSnapshot{
          .job_id = job_id,
          .status = "running",
          .mode = params.mode,
          .intent = (params.mode == "diagnose") ? "x_origin_debug" : "pending",
          .attach_evidence = (params.mode == "diagnose") || params.explicit_evidence,
          .model = "",
          .headline = "Thinking with Ollama…",
          .detail = "",
          .partial_text = "",
          .citations = {},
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
    yyjson_mut_obj_add_strncpy(d, r, "intent", exec.intent.data(), exec.intent.size());
    yyjson_mut_obj_add_bool(d, r, "used_evidence", exec.used_evidence);
    yyjson_mut_obj_add_bool(d, r, "cancelled", exec.cancelled);
    yyjson_mut_obj_add_strncpy(d, r, "model", exec.model.data(), exec.model.size());
    yyjson_mut_obj_add_strncpy(d, r, "headline", exec.headline.data(), exec.headline.size());
    yyjson_mut_obj_add_strncpy(d, r, "detail", exec.detail.data(), exec.detail.size());
    yyjson_mut_val* cits = yyjson_mut_arr(d);
    for (const std::string& c : exec.citations) {
      yyjson_mut_arr_add_strncpy(d, cits, c.data(), c.size());
    }
    yyjson_mut_obj_add_val(d, r, "citations", cits);
    if (yyjson_doc* wdoc = yyjson_read(ws_json.data(), ws_json.size(), 0); wdoc != nullptr) {
      yyjson_mut_obj_add_val(d, r, "workspace", yyjson_val_mut_copy(d, yyjson_doc_get_root(wdoc)));
      yyjson_doc_free(wdoc);
    }
    return detail::WriteMut(d);
  }

  return std::nullopt;
}

}  // namespace svpp::studio
