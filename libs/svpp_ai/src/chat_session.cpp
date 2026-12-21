/// @file chat_session.cpp
/// @brief Multi-turn agent chat session loop, KV-cache metrics, and thread compaction
///        (`libs/svpp_ai`).

#include "svpp/ai/chat_session.hpp"

#include <fmt/format.h>

#include <algorithm>
#include <cmath>
#include <string>
#include <string_view>
#include <utility>

namespace svpp::ai {

namespace {

constexpr std::string_view kStaticSystemPromptCore =
    "You are SV++ Studio Copilot, an expert IEEE 1800-2023 SystemVerilog, IEEE 1666 SystemC, "
    "UPF 3.1 low-power, CRAVE constrained-random (CRV), and FC4SC functional coverage "
    "verification architect.\n"
    "\n"
    "Rules:\n"
    "- Ground every RTL/waveform claim in tool outputs or provided workspace context. Never "
    "invent signal values, timestamps, or file:line citations.\n"
    "- Cite exact hierarchical signal paths, timestamps (`signal @ t=N`), and `file:line` "
    "locations when available.\n"
    "- Use tools proactively to inspect the design, read RTL source, query waveforms, trace "
    "X-origins, compute active driver cones, run counterfactual what-if probes, or inspect "
    "verification status.\n"
    "- For conversational greetings or general SystemVerilog/DV questions, answer directly and "
    "concisely without unnecessary tool calls.\n"
    "- Format replies in clean Markdown (headings, bullet lists, tables, and fenced "
    "```systemverilog code blocks). Keep explanations crisp and actionable for senior DV "
    "engineers.\n"
    "- SV++ CLI reference: `sv++ run <files>`, `sv++ check`, `sv++ diff-traces`, `sv++ mcp`, "
    "`--upf <file>`, `--lp-lint`, `--vcd/--fst`, `--cov-report`, `--vpi <lib>`.";

uint64_t EstimateMessageTokens(const ChatMessage& m) noexcept {
  size_t chars = m.role.size() + m.content.size() + m.tool_name.size() + 16u;
  for (const ChatToolCall& tc : m.tool_calls) {
    chars += tc.name.size() + tc.arguments_json.size() + 16u;
  }
  return static_cast<uint64_t>((chars + 3u) / 4u);
}

void UpdateThreadMetrics(ChatThread& thread, ChatMetrics& metrics, uint32_t ctx_len,
                         uint64_t total_est_tokens, bool had_prior_turn) {
  metrics.context_length = (ctx_len >= 1024u) ? ctx_len : kDefaultContextLength;
  const uint64_t effective_used =
      std::max<uint64_t>(total_est_tokens, metrics.prompt_eval_count + metrics.eval_count);
  const double raw_pct =
      (100.0 * static_cast<double>(effective_used)) / static_cast<double>(metrics.context_length);
  metrics.context_pct = std::min(100.0, std::round(raw_pct * 10.0) / 10.0);
  metrics.auto_compact_recommended = (metrics.context_pct >= 70.0);

  if (had_prior_turn) {
    // On Ollama KV-cache reuse, prompt_eval_count only evaluates newly appended suffix tokens
    // (strictly smaller than the full cumulative context) OR prefill completes rapidly.
    const bool partial_prefill = (metrics.prompt_eval_count > 0u) && (total_est_tokens > 0u) &&
                                 (metrics.prompt_eval_count * 10u <= total_est_tokens * 8u);
    const bool fast_prefill = (metrics.prompt_eval_count > 0u) && (metrics.prompt_eval_ms > 0.0) &&
                              (metrics.prompt_eval_ms < 250.0);
    metrics.kv_cache_likely_hit = partial_prefill || fast_prefill ||
                                  (metrics.prompt_eval_count == 0u && metrics.eval_count > 0u);
  } else {
    metrics.kv_cache_likely_hit = false;
  }

  thread.last_metrics = metrics;
  thread.prev_estimated_tokens = effective_used;
}

ChatMessage MakeMsg(std::string role, std::string content) {
  ChatMessage m;
  m.role = std::move(role);
  m.content = std::move(content);
  return m;
}

}  // namespace

std::string BuildStaticSystemPrompt(std::string_view custom_suffix) {
  std::string out(kStaticSystemPromptCore);
  if (!custom_suffix.empty()) {
    out.append("\n\nUser Custom Instructions:\n");
    out.append(custom_suffix);
  }
  return out;
}

void ChatThread::EnsureSystemPrefix() {
  const std::string expected = BuildStaticSystemPrompt(custom_instructions);
  if (messages.empty() || messages.front().role != "system") {
    messages.insert(messages.begin(), MakeMsg("system", expected));
  }
}

void ChatThread::SetCustomInstructions(std::string suffix) {
  custom_instructions = std::move(suffix);
  const std::string rebuilt = BuildStaticSystemPrompt(custom_instructions);
  if (messages.empty() || messages.front().role != "system") {
    messages.insert(messages.begin(), MakeMsg("system", rebuilt));
  } else {
    messages.front().content = rebuilt;
  }
}

void ChatThread::AppendUserTurn(std::string_view user_text, std::string_view dynamic_context) {
  EnsureSystemPrefix();
  std::string content;
  if (!dynamic_context.empty()) {
    content = fmt::format("{}\n\n[Workspace Context]\n{}", user_text, dynamic_context);
  } else {
    content.assign(user_text);
  }
  messages.push_back(MakeMsg("user", std::move(content)));
}

void ChatThread::ClearTurns() {
  const std::string sys = BuildStaticSystemPrompt(custom_instructions);
  messages.clear();
  messages.push_back(MakeMsg("system", sys));
  ui_messages.clear();
  last_metrics = ChatMetrics{};
  prev_estimated_tokens = 0;
  turn_count = 0;
  context_length_queried = false;
}

uint64_t ChatThread::EstimateTokens() const noexcept {
  uint64_t total = 0;
  for (const ChatMessage& m : messages) {
    total += EstimateMessageTokens(m);
  }
  return total;
}

std::string TruncateToolOutput(std::string_view raw, size_t max_bytes) {
  if (raw.size() <= max_bytes) {
    return std::string(raw);
  }
  if (max_bytes < 64u) {
    return std::string(raw.substr(0, max_bytes));
  }
  std::string out(raw.substr(0, max_bytes - 48u));
  out.append(fmt::format("\n... [truncated {} bytes]", raw.size() - (max_bytes - 48u)));
  return out;
}

Result<AgentTurnResult> RunAgentTurn(const OllamaClient& client, ChatThread& thread,
                                     std::string_view model, const std::vector<ChatToolSpec>& tools,
                                     const ToolExecutor& executor,
                                     const AgentTurnCallbacks& callbacks,
                                     const std::atomic<bool>* cancel, uint32_t max_tool_rounds,
                                     size_t max_tool_output_bytes) {
  thread.EnsureSystemPrefix();
  const bool had_prior_turn = (thread.turn_count > 0u);
  uint32_t ctx_len = thread.last_metrics.context_length;
  if (!thread.context_length_queried || ctx_len < 1024u) {
    ctx_len = client.QueryModelContextLength(model, cancel);
    thread.last_metrics.context_length = ctx_len;
    thread.context_length_queried = true;
  }

  AgentTurnResult result;
  result.model.assign(model);
  bool use_tools = !tools.empty();
  const uint32_t rounds = std::max<uint32_t>(1u, max_tool_rounds);

  for (uint32_t round = 0; round < rounds; ++round) {
    if (cancel != nullptr && cancel->load(std::memory_order_acquire)) {
      result.cancelled = true;
      return result;
    }

    ChatRequest req;
    req.model.assign(model);
    req.messages = thread.messages;
    if (use_tools) {
      req.tools = tools;
    }
    req.keep_alive = thread.keep_alive.empty() ? std::string(kDefaultKeepAlive) : thread.keep_alive;
    req.max_tokens = 1536u;
    req.stream = true;

    auto chat_res = client.ChatStream(req, callbacks.on_token, cancel);
    if (!chat_res.has_value()) {
      if (cancel != nullptr && cancel->load(std::memory_order_acquire)) {
        result.cancelled = true;
        return result;
      }
      return std::unexpected(chat_res.error());
    }

    // Automatic graceful fallback when the selected local model rejects `tools` with HTTP 400.
    if (chat_res->tools_rejected_400 && use_tools) {
      use_tools = false;
      result.tools_fallback_used = true;
      req.tools.clear();
      chat_res = client.ChatStream(req, callbacks.on_token, cancel);
      if (!chat_res.has_value()) {
        if (cancel != nullptr && cancel->load(std::memory_order_acquire)) {
          result.cancelled = true;
          return result;
        }
        return std::unexpected(chat_res.error());
      }
    }

    result.metrics = chat_res->metrics;

    // If the model requested native tool calls, execute them and append `role:"tool"` messages.
    if (!chat_res->tool_calls.empty() && executor) {
      ChatMessage asst_tc;
      asst_tc.role = "assistant";
      asst_tc.content = chat_res->content;
      asst_tc.tool_calls = chat_res->tool_calls;
      thread.messages.push_back(std::move(asst_tc));

      for (const ChatToolCall& tc : chat_res->tool_calls) {
        if (cancel != nullptr && cancel->load(std::memory_order_acquire)) {
          result.cancelled = true;
          return result;
        }
        if (callbacks.on_tool_start) {
          callbacks.on_tool_start(ToolCallEvent{
              .call_id = tc.id,
              .tool_name = tc.name,
              .arguments_json = tc.arguments_json,
          });
        }

        ToolExecutionResult exec_res = executor(tc);
        exec_res.output_json = TruncateToolOutput(exec_res.output_json, max_tool_output_bytes);
        if (exec_res.evidence_json.has_value()) {
          result.used_evidence = true;
        }
        for (const std::string& cit : exec_res.citations) {
          if (std::ranges::find(result.citations, cit) == result.citations.end()) {
            result.citations.push_back(cit);
          }
        }

        result.tool_records.push_back(ChatUiToolRecord{
            .call_id = tc.id,
            .tool_name = tc.name,
            .arguments_json = tc.arguments_json,
            .ok = exec_res.ok,
            .summary = exec_res.summary,
            .output_json = exec_res.output_json,
            .evidence_json = exec_res.evidence_json,
            .proposed_decision = exec_res.proposed_decision,
        });

        if (callbacks.on_tool_done) {
          callbacks.on_tool_done(ToolDoneEvent{
              .call_id = tc.id,
              .tool_name = tc.name,
              .result = exec_res,
          });
        }

        ChatMessage tool_msg;
        tool_msg.role = "tool";
        tool_msg.content = exec_res.output_json;
        tool_msg.tool_name = tc.name;
        tool_msg.tool_call_id = tc.id;
        thread.messages.push_back(std::move(tool_msg));
      }
      continue;
    }

    // Final assistant synthesis turn.
    result.content = std::move(chat_res->content);
    thread.messages.push_back(MakeMsg("assistant", result.content));
    const uint64_t total_est = thread.EstimateTokens();
    UpdateThreadMetrics(thread, result.metrics, ctx_len, total_est, had_prior_turn);
    ++thread.turn_count;
    return result;
  }

  // Reached max_tool_rounds without a final text response; perform one synthesis round without
  // tools so the user always gets a concrete final reply.
  if (cancel != nullptr && cancel->load(std::memory_order_acquire)) {
    result.cancelled = true;
    return result;
  }
  ChatRequest final_req;
  final_req.model.assign(model);
  final_req.messages = thread.messages;
  final_req.keep_alive =
      thread.keep_alive.empty() ? std::string(kDefaultKeepAlive) : thread.keep_alive;
  final_req.max_tokens = 1024u;
  final_req.stream = true;
  auto synth_res = client.ChatStream(final_req, callbacks.on_token, cancel);
  if (!synth_res.has_value()) {
    if (cancel != nullptr && cancel->load(std::memory_order_acquire)) {
      result.cancelled = true;
      return result;
    }
    return std::unexpected(synth_res.error());
  }
  result.content = std::move(synth_res->content);
  result.metrics = synth_res->metrics;
  thread.messages.push_back(MakeMsg("assistant", result.content));
  const uint64_t total_est = thread.EstimateTokens();
  UpdateThreadMetrics(thread, result.metrics, ctx_len, total_est, had_prior_turn);
  ++thread.turn_count;
  return result;
}

Result<std::string> CompactThread(const OllamaClient& client, ChatThread& thread,
                                  std::string_view model, const std::atomic<bool>* cancel) {
  thread.EnsureSystemPrefix();
  if (thread.messages.size() <= 2u) {
    return std::string("Conversation is already compact (nothing to summarize).");
  }

  // Preserve `messages[0]` (the static KV-cache system prompt) 100% verbatim.
  const ChatMessage frozen_system = thread.messages.front();

  std::string transcript;
  for (size_t i = 1u; i < thread.messages.size(); ++i) {
    const ChatMessage& m = thread.messages[i];
    const std::string snippet = TruncateToolOutput(m.content, 400u);
    transcript.append(fmt::format("[{}] {}\n", m.role, snippet));
  }

  std::string summary;
  if (!model.empty()) {
    ChatRequest req;
    req.model.assign(model);
    req.keep_alive = thread.keep_alive.empty() ? std::string(kDefaultKeepAlive) : thread.keep_alive;
    req.max_tokens = 512u;
    req.stream = true;
    req.messages.push_back(frozen_system);
    req.messages.push_back(MakeMsg(
        "user",
        fmt::format(
            "Summarize the prior debugging conversation below into a concise pinned engineering "
            "memory block (key signals, timestamps, file:line citations, root causes, and open "
            "questions). Keep it under 200 words:\n\n{}",
            TruncateToolOutput(transcript, 6000u))));
    if (auto res = client.ChatStream(req, {}, cancel); res.has_value() && !res->content.empty()) {
      summary = std::move(res->content);
    }
  }

  if (summary.empty()) {
    // Deterministic offline compaction fallback.
    summary = fmt::format("Compacted {} prior messages:\n{}", thread.messages.size() - 1u,
                          TruncateToolOutput(transcript, 1200u));
  }

  // Keep the static system prompt untouched at index 0, followed by the pinned summary pair.
  thread.messages.clear();
  thread.messages.push_back(frozen_system);
  thread.messages.push_back(MakeMsg("user", fmt::format("[Compacted Conversation Summary #{}]\n{}",
                                                        thread.compaction_count + 1u, summary)));
  thread.messages.push_back(
      MakeMsg("assistant", "Understood. I will continue using this compacted debugging summary."));
  ++thread.compaction_count;

  const uint64_t new_est = thread.EstimateTokens();
  const uint32_t ctx_len = (thread.last_metrics.context_length >= 1024u)
                               ? thread.last_metrics.context_length
                               : kDefaultContextLength;
  thread.last_metrics.context_pct = std::min(
      100.0,
      std::round((100.0 * static_cast<double>(new_est)) / static_cast<double>(ctx_len) * 10.0) /
          10.0);
  thread.last_metrics.auto_compact_recommended = (thread.last_metrics.context_pct >= 70.0);
  thread.prev_estimated_tokens = new_est;
  return summary;
}

}  // namespace svpp::ai
