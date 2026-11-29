// =============================================================================
// svpp/ai/chat_session.hpp — KV-Cache-Disciplined Multi-Turn Agent Chat Session
// =============================================================================
//
// Maintains append-only `/api/chat` conversation threads with:
//   - 100% static system prompt prefix (ZERO dynamic cursor times, signal names,
//     or timestamps injected into `messages[0]`)
//   - Dynamic workspace state (`design`, `C1`/`C2`, selected signal, `@mentions`)
//     attached strictly inside the trailing `user` message turn
//   - Bounded tool-calling agent loop (`tool_calls` -> `role:"tool"` -> synthesis)
//     with automatic graceful fallback when a model rejects `tools` (HTTP 400)
//   - Context-window & KV-cache hit telemetry + `/compact` summarization
// =============================================================================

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
[[nodiscard]] std::string BuildStaticSystemPrompt(std::string_view custom_suffix = "");

/// Outcome returned by a host-executed tool callback during an agent turn.
struct ToolExecutionResult {
  bool ok = true;
  std::string summary;
  std::string output_json;
  std::optional<std::string> evidence_json;
  std::vector<std::string> citations;
  bool mutated_ui = false;
  bool proposed_decision = false;
};

struct ToolCallEvent {
  std::string call_id;
  std::string tool_name;
  std::string arguments_json;
};

struct ToolDoneEvent {
  std::string call_id;
  std::string tool_name;
  ToolExecutionResult result;
};

/// Persisted UI record of a tool invocation inside an assistant turn.
struct ChatUiToolRecord {
  std::string call_id;
  std::string tool_name;
  std::string arguments_json;
  bool ok = true;
  std::string summary;
  std::string output_json;
  std::optional<std::string> evidence_json;
  bool proposed_decision = false;
};

/// UI-facing conversation message stored per thread so switching threads restores state.
struct ChatUiMessage {
  std::string id;
  std::string job_id;
  std::string role;  ///< "user" | "assistant" | "error"
  std::string headline;
  std::string detail;
  std::string model;
  std::string intent;
  bool used_evidence = false;
  bool cancelled = false;
  std::vector<std::string> citations;
  std::vector<ChatUiToolRecord> tool_calls;
};

/// Append-only multi-turn conversation thread preserving a static KV-cache prefix.
struct ChatThread {
  std::string id;
  std::string title = "New Chat";
  uint64_t created_at_ms = 0;
  uint64_t updated_at_ms = 0;
  std::string custom_instructions;
  std::string keep_alive = std::string(kDefaultKeepAlive);
  std::vector<ChatMessage> messages;
  std::vector<ChatUiMessage> ui_messages;
  ChatMetrics last_metrics;
  uint64_t prev_estimated_tokens = 0;
  uint32_t turn_count = 0;
  uint32_t compaction_count = 0;

  /// Ensures `messages[0]` is the frozen static `role:"system"` message.
  void EnsureSystemPrefix();

  /// Updates the user custom suffix (rebuilds `messages[0]` only on explicit settings change).
  void SetCustomInstructions(std::string suffix);

  /// Appends a new `role:"user"` turn with optional trailing workspace context metadata.
  void AppendUserTurn(std::string_view user_text, std::string_view dynamic_context = "");

  /// Clears conversation turns while preserving `messages[0]` and settings.
  void ClearTurns();

  /// Rough token estimate (~4 chars/token) used for compaction guidance and KV-cache heuristics.
  [[nodiscard]] uint64_t EstimateTokens() const noexcept;
};

using ToolExecutor = std::function<ToolExecutionResult(const ChatToolCall& call)>;

struct AgentTurnCallbacks {
  StreamCallback on_token;
  std::function<void(const ToolCallEvent&)> on_tool_start;
  std::function<void(const ToolDoneEvent&)> on_tool_done;
};

struct AgentTurnResult {
  std::string model;
  std::string content;
  ChatMetrics metrics;
  std::vector<ChatUiToolRecord> tool_records;
  std::vector<std::string> citations;
  bool tools_fallback_used = false;
  bool used_evidence = false;
  bool cancelled = false;
};

/// Truncates large tool payloads cleanly so local model context windows stay bounded.
[[nodiscard]] std::string TruncateToolOutput(std::string_view raw, size_t max_bytes = 4096);

/// Executes one multi-turn `/api/chat` agent turn on `thread`:
///   - Keeps `thread.messages[0]` + `tools[]` 100% immutable across rounds/turns
///   - Runs up to `max_tool_rounds` tool-calling loops (`tool_calls` -> `role:"tool"`)
///   - Gracefully retries without `tools` if Ollama rejects `tools` with HTTP 400
///   - Updates KV-cache & context-window telemetry on `thread.last_metrics`
[[nodiscard]] Result<AgentTurnResult> RunAgentTurn(
    const OllamaClient& client, ChatThread& thread, std::string_view model,
    const std::vector<ChatToolSpec>& tools, const ToolExecutor& executor,
    const AgentTurnCallbacks& callbacks, const std::atomic<bool>* cancel = nullptr,
    uint32_t max_tool_rounds = 6, size_t max_tool_output_bytes = 4096);

/// Summarizes older turns in `thread` into a single pinned summary block while preserving
/// the static `messages[0]` system prompt verbatim. Falls back to deterministic local
/// summarization when Ollama is unavailable.
[[nodiscard]] Result<std::string> CompactThread(const OllamaClient& client, ChatThread& thread,
                                                std::string_view model,
                                                const std::atomic<bool>* cancel = nullptr);

}  // namespace svpp::ai
