/// @file chat_session.hpp
/// @brief KV-cache-disciplined multi-turn agent chat session and context compaction
///        (`libs/svpp_ai`).
///
/// Maintains append-only `/api/chat` conversation threads with:
///   - 100% static system prompt prefix (ZERO dynamic cursor times, signal names,
///     or timestamps injected into `messages[0]`).
///   - Dynamic workspace state (`design`, `C1`/`C2`, selected signal, `@mentions`)
///     attached strictly inside the trailing `user` message turn.
///   - Bounded tool-calling agent loop (`tool_calls` -> `role:"tool"` -> synthesis)
///     with automatic graceful fallback when a model rejects `tools` (HTTP 400).
///   - Context-window & KV-cache hit telemetry plus `/compact` summarization.

#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "svpp/ai/ollama.hpp"

namespace svpp::ai {

/// Builds the 100% static SV++ Studio Copilot system prompt prefix.
/// Contains NO dynamic cursor times, active signals, or timestamps.
/// @param custom_suffix Optional user-configured instruction suffix appended at the end.
/// @return Immutable system prompt string suitable for `messages[0]`.
[[nodiscard]] std::string BuildStaticSystemPrompt(std::string_view custom_suffix = "");

/// Outcome returned by a host-executed tool callback during an agent turn.
struct ToolExecutionResult {
  bool ok = true;           ///< `true` if the tool call succeeded.
  std::string summary;      ///< One-line human-readable tool outcome summary.
  std::string output_json;  ///< Serialized JSON payload returned to the model.
  std::optional<std::string>
      evidence_json;                   ///< Optional `svpp.evidence/1` JSON produced by the tool.
  std::vector<std::string> citations;  ///< Extracted signal/source citations from the tool output.
  bool mutated_ui = false;             ///< `true` if the tool updated Studio UI state.
  bool proposed_decision = false;      ///< `true` if the tool opened a HITL decision card.
};

/// Event emitted immediately before executing a model-requested tool call.
struct ToolCallEvent {
  std::string call_id;         ///< Unique tool call identifier.
  std::string tool_name;       ///< Name of the tool being invoked.
  std::string arguments_json;  ///< Serialized JSON arguments passed to the tool.
};

/// Event emitted immediately after a tool invocation finishes.
struct ToolDoneEvent {
  std::string call_id;         ///< Matching tool call identifier.
  std::string tool_name;       ///< Name of the completed tool.
  ToolExecutionResult result;  ///< Execution outcome and truncated JSON output.
};

/// Persisted UI record of a tool invocation inside an assistant turn.
struct ChatUiToolRecord {
  std::string call_id;                       ///< Unique tool call identifier.
  std::string tool_name;                     ///< Invoked tool name.
  std::string arguments_json;                ///< Serialized JSON arguments.
  bool ok = true;                            ///< `true` if the tool succeeded.
  std::string summary;                       ///< Short human-readable outcome summary.
  std::string output_json;                   ///< Bounded JSON output returned to the model.
  std::optional<std::string> evidence_json;  ///< Optional evidence packet attached to the UI card.
  bool proposed_decision = false;            ///< `true` if this call proposed a HITL decision.
};

/// UI-facing conversation message stored per thread so switching threads restores state.
struct ChatUiMessage {
  std::string id;                      ///< Unique message identifier.
  std::string job_id;                  ///< Associated async job identifier, if any.
  std::string role;                    ///< Message role (`"user"`, `"assistant"`, or `"error"`).
  std::string headline;                ///< Short summary/title shown in UI cards.
  std::string detail;                  ///< Full Markdown message body.
  std::string model;                   ///< Model tag that generated this message.
  std::string intent;                  ///< Classified intent string for user/assistant pairing.
  bool used_evidence = false;          ///< `true` if evidence packets grounded this message.
  bool cancelled = false;              ///< `true` if generation was cancelled mid-turn.
  std::vector<std::string> citations;  ///< Collected signal/location citations.
  std::vector<ChatUiToolRecord> tool_calls;  ///< Tool calls executed during this assistant turn.
};

/// Append-only multi-turn conversation thread preserving a static KV-cache prefix.
struct ChatThread {
  std::string id;                   ///< Stable thread identifier.
  std::string title = "New Chat";   ///< Display title shown in the thread list.
  uint64_t created_at_ms = 0;       ///< Creation timestamp in epoch milliseconds.
  uint64_t updated_at_ms = 0;       ///< Last-updated timestamp in epoch milliseconds.
  std::string custom_instructions;  ///< Optional user suffix appended to `messages[0]`.
  std::string keep_alive = std::string(kDefaultKeepAlive);  ///< Ollama `keep_alive` policy.
  std::vector<ChatMessage> messages;       ///< Full append-only `/api/chat` message list.
  std::vector<ChatUiMessage> ui_messages;  ///< Persisted UI message cards for this thread.
  ChatMetrics last_metrics;                ///< Telemetry from the most recent completed turn.
  uint64_t prev_estimated_tokens = 0;      ///< Estimated token count after the previous turn.
  uint32_t turn_count = 0;                 ///< Number of completed assistant turns.
  uint32_t compaction_count = 0;           ///< Number of `/compact` operations applied.
  bool context_length_queried = false;     ///< `true` once `/api/show` context length was probed.

  /// Ensures `messages[0]` is the frozen static `role:"system"` message.
  void EnsureSystemPrefix();

  /// Updates the user custom suffix (rebuilds `messages[0]` only on explicit settings change).
  /// @param suffix New custom instruction suffix string.
  void SetCustomInstructions(std::string suffix);

  /// Appends a new `role:"user"` turn with optional trailing workspace context metadata.
  /// @param user_text Raw user message text.
  /// @param dynamic_context Optional per-turn workspace state appended after `user_text`.
  void AppendUserTurn(std::string_view user_text, std::string_view dynamic_context = "");

  /// Clears conversation turns while preserving `messages[0]` and settings.
  void ClearTurns();

  /// Rough token estimate (~4 chars/token) used for compaction guidance and KV-cache heuristics.
  /// @return Estimated token count across all messages in `messages`.
  [[nodiscard]] uint64_t EstimateTokens() const noexcept;
};

/// Callback signature invoked by `RunAgentTurn` to execute a single model-requested tool call.
using ToolExecutor = std::function<ToolExecutionResult(const ChatToolCall& call)>;

/// Optional streaming and tool-lifecycle callbacks invoked during `RunAgentTurn`.
struct AgentTurnCallbacks {
  StreamCallback on_token;  ///< Invoked for each streamed text delta.
  std::function<void(const ToolCallEvent&)> on_tool_start;  ///< Invoked before each tool call runs.
  std::function<void(const ToolDoneEvent&)>
      on_tool_done;  ///< Invoked after each tool call finishes.
};

/// Aggregated result of a completed or cancelled multi-round agent turn.
struct AgentTurnResult {
  std::string model;    ///< Model tag executed for this turn.
  std::string content;  ///< Final synthesized assistant response text.
  ChatMetrics metrics;  ///< KV-cache and context metrics for the final round.
  std::vector<ChatUiToolRecord> tool_records;  ///< All tool invocations executed during this turn.
  std::vector<std::string> citations;          ///< Deduplicated citations gathered from tool calls.
  bool tools_fallback_used = false;  ///< `true` if tools were dropped after HTTP 400 fallback.
  bool used_evidence = false;        ///< `true` if any tool returned an evidence packet.
  bool cancelled = false;            ///< `true` if the turn terminated due to cancellation.
};

/// Truncates large tool payloads cleanly so local model context windows stay bounded.
/// @param raw Unbounded serialized tool output string.
/// @param max_bytes Maximum allowed output byte length.
/// @return Original string if within budget, or truncated string with byte-count notice.
[[nodiscard]] std::string TruncateToolOutput(std::string_view raw, size_t max_bytes = 4096);

/// Executes one multi-turn `/api/chat` agent turn on `thread`:
///   - Keeps `thread.messages[0]` + `tools[]` 100% immutable across rounds/turns.
///   - Runs up to `max_tool_rounds` tool-calling loops (`tool_calls` -> `role:"tool"`).
///   - Gracefully retries without `tools` if Ollama rejects `tools` with HTTP 400.
///   - Updates KV-cache & context-window telemetry on `thread.last_metrics`.
/// @param client Loopback Ollama client.
/// @param thread Conversation thread mutated in place with tool and assistant messages.
/// @param model Target Ollama model tag.
/// @param tools Fixed-order tool schemas exposed to the model.
/// @param executor Host callback executing model-requested tools.
/// @param callbacks Optional token streaming and tool event observers.
/// @param cancel Optional atomic cancellation flag.
/// @param max_tool_rounds Maximum number of consecutive tool-calling rounds before forced
/// synthesis.
/// @param max_tool_output_bytes Maximum byte length retained per tool output message.
/// @return `AgentTurnResult` on completion/cancellation, or an `Error` on transport failure.
[[nodiscard]] Result<AgentTurnResult> RunAgentTurn(
    const OllamaClient& client, ChatThread& thread, std::string_view model,
    const std::vector<ChatToolSpec>& tools, const ToolExecutor& executor,
    const AgentTurnCallbacks& callbacks, const std::atomic<bool>* cancel = nullptr,
    uint32_t max_tool_rounds = 6, size_t max_tool_output_bytes = 4096);

/// Summarizes older turns in `thread` into a single pinned summary block while preserving
/// the static `messages[0]` system prompt verbatim. Falls back to deterministic local
/// summarization when Ollama is unavailable.
/// @param client Loopback Ollama client.
/// @param thread Conversation thread compacted in place.
/// @param model Ollama model tag used for summarization (empty triggers offline fallback).
/// @param cancel Optional atomic cancellation flag.
/// @return Generated or fallback summary text, or an `Error`.
[[nodiscard]] Result<std::string> CompactThread(const OllamaClient& client, ChatThread& thread,
                                                std::string_view model,
                                                const std::atomic<bool>* cancel = nullptr);

}  // namespace svpp::ai
