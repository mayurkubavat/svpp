/// @file ollama.hpp
/// @brief Loopback-only local Ollama companion client, model router, prompt intent classifier,
///        and evidence-grounded AI workflows (`libs/svpp_ai`).
///
/// Isolated optional companion library kept strictly outside `svpp_base`, `svpp_ir`,
/// `svpp_frontend`, `svpp_sim`, `svpp_wavedb`, `svpp_query`, and `svpp_mcp`. Talks ONLY to
/// loopback (`127.0.0.1` / `localhost`) Ollama over raw OS TCP sockets (zero libcurl/OpenSSL,
/// `-fno-exceptions`):
///   - `OllamaClient`: `GET /api/tags`, `GET /api/ps`, `POST /api/show`, `POST /api/chat`,
///     `POST /api/generate`, and `ProbeHealth`.
///   - `ModelRouter`: routes `kFast` and `kCoder` roles against installed `/api/tags` models.
///   - `ClassifyPromptIntent`: distinguishes conversational/general prompts from targeted
///     debug, signal, X-origin, driver-cone, or diff queries.
///   - `AiCompanion`: evidence-grounded `DiagnoseFromEvidence*`, `TriageDivergence`, and
///     conversational `ChatStream`.

#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "svpp/base/error.hpp"
#include "svpp/wavedb/wavedb.hpp"

/// Loopback-only local Ollama client, model routing, and agent chat session APIs.
namespace svpp::ai {

/// Default model tag selected for fast conversational replies (`ModelRole::kFast`).
inline constexpr std::string_view kDefaultFastModel = "gemma3:12b";
/// Default model tag selected for RTL/evidence debugging (`ModelRole::kCoder`).
inline constexpr std::string_view kDefaultCoderModel = "qwen2.5-coder:7b";
/// Default Ollama `keep_alive` duration sent on chat/generate requests.
inline constexpr std::string_view kDefaultKeepAlive = "60m";
/// Fallback context window size (in tokens) when `/api/show` cannot be queried.
inline constexpr uint32_t kDefaultContextLength = 32768u;

/// Logical routing role used by `ModelRouter`.
enum class ModelRole : uint8_t {
  kFast,   ///< Low-latency conversational / general Q&A model role.
  kCoder,  ///< Code/evidence-debugging & tool-calling model role.
};

/// Result of resolving a `ModelRole` against installed Ollama models.
struct ModelSelection {
  ModelRole role = ModelRole::kFast;  ///< Requested routing role.
  std::string requested;              ///< Preferred model tag requested for `role`.
  std::string resolved;               ///< Actual installed model tag selected.
  bool fallback_used = false;  ///< `true` if `requested` was absent and a fallback was chosen.
  std::vector<std::string>
      available_models;  ///< Full list of installed tags reported by `/api/tags`.
};

/// Loopback network endpoint and timeout configuration for `OllamaClient`.
struct OllamaEndpoint {
  std::string host = "127.0.0.1";  ///< Target host (must be `"127.0.0.1"` or `"localhost"`).
  uint16_t port = 11434;           ///< Loopback TCP port (must be non-zero).
  uint32_t timeout_ms = 5000;      ///< Socket connect/send/idle read timeout in milliseconds.
};

/// Inferred local model capability flags used by UI model selectors and tool-calling logic.
struct OllamaModelCapabilities {
  bool tools = true;    ///< `true` if the model family supports native Ollama tool calls.
  bool chat = true;     ///< `true` if the model supports chat/generation (false for embeddings).
  bool vision = false;  ///< `true` if the model is a vision / multimodal model.
  bool vision_only_warning =
      false;  ///< `true` if vision-oriented model lacks reliable agent tool calling.
};

/// Metadata for one installed local Ollama model combined from `/api/tags` and `/api/ps`.
struct OllamaModelInfo {
  std::string name;                                 ///< Model tag name (e.g. `"qwen2.5-coder:7b"`).
  uint64_t size_bytes = 0;                          ///< On-disk model weight size in bytes.
  std::string parameter_size;                       ///< Parameter count label (e.g. `"7B"`).
  std::string quantization;                         ///< Quantization level label (e.g. `"Q4_K_M"`).
  std::string family;                               ///< Architecture family (e.g. `"qwen2"`).
  bool loaded_in_vram = false;                      ///< `true` if currently resident in `/api/ps`.
  uint32_t context_length = kDefaultContextLength;  ///< Context window length in tokens.
  OllamaModelCapabilities capabilities;             ///< Inferred capability flags.
};

/// Snapshot of local Ollama server reachability, installed models, and default routing.
struct OllamaHealth {
  bool reachable = false;           ///< `true` if loopback Ollama responded to `/api/tags`.
  std::string host = "127.0.0.1";   ///< Configured endpoint host.
  uint16_t port = 11434;            ///< Configured endpoint TCP port.
  std::vector<std::string> models;  ///< Installed model tag names.
  std::vector<OllamaModelInfo> model_infos;  ///< Detailed metadata for installed models.
  std::optional<std::string> fast_model;     ///< Resolved `ModelRole::kFast` model tag, if any.
  std::optional<std::string> coder_model;    ///< Resolved `ModelRole::kCoder` model tag, if any.
  std::string error;                         ///< Diagnostic message when unreachable or empty.
};

/// Single native tool invocation returned by Ollama `/api/chat`.
struct ChatToolCall {
  std::string id;              ///< Call identifier assigned by Ollama or synthesized sequentially.
  std::string name;            ///< Invoked tool function name.
  std::string arguments_json;  ///< Serialized JSON object of tool arguments.
};

/// Single message entry in an append-only `/api/chat` conversation history.
struct ChatMessage {
  std::string role;          ///< Message role (`"system"`, `"user"`, `"assistant"`, `"tool"`).
  std::string content;       ///< Textual message body or serialized tool output.
  std::string tool_name;     ///< Tool name populated on `"tool"` role messages.
  std::string tool_call_id;  ///< Matching `ChatToolCall::id` on `"tool"` role messages.
  std::vector<ChatToolCall> tool_calls;  ///< Native tool calls requested by an `"assistant"` turn.
};

/// Compact OpenAI/Ollama-compatible tool schema passed in fixed order inside `tools[]`.
struct ChatToolSpec {
  std::string name;             ///< Unique tool function name.
  std::string description;      ///< Short human/model-readable tool description.
  std::string parameters_json;  ///< Raw JSON object string for `function.parameters`.
};

/// KV-cache and context-window telemetry parsed from Ollama's final NDJSON chunk.
struct ChatMetrics {
  uint64_t prompt_eval_count = 0;        ///< Prompt tokens evaluated by Ollama for this round.
  uint64_t prompt_eval_duration_ns = 0;  ///< Prompt evaluation duration in nanoseconds.
  uint64_t eval_count = 0;               ///< Output tokens generated by Ollama for this round.
  uint64_t eval_duration_ns = 0;         ///< Output generation duration in nanoseconds.
  uint32_t context_length = kDefaultContextLength;  ///< Effective context window size in tokens.
  double context_pct = 0.0;               ///< Estimated percentage of context window occupied.
  double prompt_eval_ms = 0.0;            ///< Prompt evaluation latency in milliseconds.
  bool kv_cache_likely_hit = false;       ///< Heuristic indicator of KV-cache prefix reuse.
  bool auto_compact_recommended = false;  ///< `true` when `context_pct >= 70.0`.
};

/// Multi-turn `/api/chat` request payload.
struct ChatRequest {
  std::string model;                  ///< Target Ollama model tag.
  std::vector<ChatMessage> messages;  ///< Append-only conversation history.
  std::vector<ChatToolSpec> tools;    ///< Fixed-order tool schemas (empty disables tools).
  std::string keep_alive = std::string(kDefaultKeepAlive);  ///< Model residency duration string.
  uint32_t max_tokens = 1024;       ///< Maximum generated tokens (`options.num_predict`).
  std::optional<uint32_t> num_ctx;  ///< Optional explicit `options.num_ctx` override.
  bool stream = true;               ///< Enables streaming NDJSON responses.
};

/// Parsed result of a single `/api/chat` round (assistant text and/or tool calls + metrics).
struct ChatResponse {
  std::string content;                   ///< Accumulated assistant text emitted in this round.
  std::vector<ChatToolCall> tool_calls;  ///< Native tool calls emitted in this round.
  ChatMetrics metrics;                   ///< Token and timing metrics from the final NDJSON frame.
  bool tools_rejected_400 = false;  ///< `true` if the model rejected `tools` (HTTP 400 / error).
};

/// Callback invoked for each streamed text delta returned by Ollama.
using StreamCallback = std::function<void(std::string_view chunk)>;

struct ModelRouter;

/// Minimal loopback-only HTTP/1.1 client over OS TCP sockets (macOS, Linux, and Windows).
class OllamaClient {
 public:
  /// Constructs a client targeting `endpoint`.
  /// @param endpoint Loopback host, port, and timeout settings.
  explicit OllamaClient(OllamaEndpoint endpoint = {}) : endpoint_(std::move(endpoint)) {}

  /// Validates that `endpoint_.host` is strictly loopback (`127.0.0.1` or `localhost`)
  /// and `endpoint_.port` is non-zero.
  /// @return `OkStatus()` if valid, or `ErrorCode::kInvalidOption` otherwise.
  [[nodiscard]] Status ValidateLoopback() const;

  /// Lists installed local model tags via `GET /api/tags`.
  /// @param cancel Optional atomic cancellation flag polled during network I/O.
  /// @return Vector of installed model tag names, or an `Error`.
  [[nodiscard]] Result<std::vector<std::string>> ListModels(
      const std::atomic<bool>* cancel = nullptr) const;

  /// Lists installed models (`GET /api/tags`), currently VRAM-loaded status (`GET /api/ps`),
  /// and inferred capability hints (`tools`, `chat`, `vision`).
  /// @param cancel Optional atomic cancellation flag polled during network I/O.
  /// @param timeout_override_ms Optional timeout override in milliseconds (`0` uses endpoint
  /// default).
  /// @return Vector of `OllamaModelInfo` records, or an `Error`.
  [[nodiscard]] Result<std::vector<OllamaModelInfo>> ListModelInfos(
      const std::atomic<bool>* cancel = nullptr, uint32_t timeout_override_ms = 0) const;

  /// Best-effort context window query (`POST /api/show`), returning `kDefaultContextLength`
  /// when unavailable.
  /// @param model Target model tag to inspect.
  /// @param cancel Optional atomic cancellation flag.
  /// @return Context window length in tokens.
  [[nodiscard]] uint32_t QueryModelContextLength(std::string_view model,
                                                 const std::atomic<bool>* cancel = nullptr) const;

  /// Probes local Ollama reachability, installed/VRAM models, and default fast/coder models.
  /// @param router Model router used to resolve default fast and coder selections.
  /// @param probe_timeout_ms Short probe timeout cap in milliseconds.
  /// @return Populated `OllamaHealth` snapshot.
  [[nodiscard]] OllamaHealth ProbeHealth(const ModelRouter& router,
                                         uint32_t probe_timeout_ms = 1500) const;

  /// Infers local model capabilities (`tools`, `chat`, `vision`, `vision_only_warning`).
  /// @param model_name Ollama model tag name.
  /// @param family Optional model architecture family from `/api/tags`.
  /// @return Inferred `OllamaModelCapabilities`.
  [[nodiscard]] static OllamaModelCapabilities InferModelCapabilities(std::string_view model_name,
                                                                      std::string_view family = "");

  /// Serializes a `/api/chat` request body deterministically (preserving exact prefix bytes
  /// for KV-cache hits across append-only multi-turn conversations).
  /// @param req Chat request structure to serialize.
  /// @return Compact JSON string suitable for `POST /api/chat`.
  [[nodiscard]] static std::string BuildChatRequestJson(const ChatRequest& req);

  /// Runs a streaming multi-turn chat round via `POST /api/chat`.
  /// When Ollama returns HTTP 400 and `req.tools` is non-empty, returns a `ChatResponse`
  /// with `tools_rejected_400 = true` so callers can seamlessly retry without `tools`.
  /// @param req Chat request payload.
  /// @param on_chunk Optional callback invoked for each streamed text delta.
  /// @param cancel Optional atomic cancellation flag.
  /// @return `ChatResponse` on success, or an `Error`.
  [[nodiscard]] Result<ChatResponse> ChatStream(const ChatRequest& req,
                                                const StreamCallback& on_chunk,
                                                const std::atomic<bool>* cancel = nullptr) const;

  /// Runs a single non-streaming completion via `POST /api/generate`.
  /// @param model Target Ollama model tag.
  /// @param system_prompt System instruction text.
  /// @param user_prompt User prompt text.
  /// @param max_tokens Maximum tokens to generate.
  /// @param cancel Optional atomic cancellation flag.
  /// @return Full generated response text, or an `Error`.
  [[nodiscard]] Result<std::string> Generate(std::string_view model, std::string_view system_prompt,
                                             std::string_view user_prompt,
                                             uint32_t max_tokens = 512,
                                             const std::atomic<bool>* cancel = nullptr) const;

  /// Runs a streaming completion via `POST /api/generate` (`stream: true`), invoking
  /// `on_chunk` incrementally as NDJSON chunks arrive and respecting `cancel`.
  /// @param model Target Ollama model tag.
  /// @param system_prompt System instruction text.
  /// @param user_prompt User prompt text.
  /// @param on_chunk Optional callback invoked for each streamed text delta.
  /// @param cancel Optional atomic cancellation flag.
  /// @param max_tokens Maximum tokens to generate.
  /// @return Accumulated response text, or an `Error`.
  [[nodiscard]] Result<std::string> GenerateStream(std::string_view model,
                                                   std::string_view system_prompt,
                                                   std::string_view user_prompt,
                                                   const StreamCallback& on_chunk,
                                                   const std::atomic<bool>* cancel = nullptr,
                                                   uint32_t max_tokens = 512) const;

  /// Returns the immutable endpoint configuration of this client.
  /// @return Const reference to the configured `OllamaEndpoint`.
  [[nodiscard]] const OllamaEndpoint& Endpoint() const noexcept { return endpoint_; }

 private:
  [[nodiscard]] Result<std::string> RawHttpRequest(std::string_view method, std::string_view path,
                                                   std::string_view body,
                                                   const std::atomic<bool>* cancel,
                                                   uint32_t timeout_override_ms = 0) const;

  OllamaEndpoint endpoint_;
};

/// Resolves `kFast` / `kCoder` roles against installed Ollama models with chat-safe fallback.
struct ModelRouter {
  std::optional<std::string> fast_override;   ///< Optional user override for `ModelRole::kFast`.
  std::optional<std::string> coder_override;  ///< Optional user override for `ModelRole::kCoder`.

  /// Queries `client.ListModels()` and resolves the best model for `role`.
  /// @param client Loopback Ollama client.
  /// @param role Desired model role.
  /// @param cancel Optional atomic cancellation flag.
  /// @return `ModelSelection` or an `Error` if unreachable or no chat-capable model exists.
  [[nodiscard]] Result<ModelSelection> Resolve(const OllamaClient& client, ModelRole role,
                                               const std::atomic<bool>* cancel = nullptr) const;

  /// Resolves `role` against a caller-supplied list of installed model tags.
  /// Performs case-insensitive matching and skips non-chat / embedding-only models on fallback.
  /// @param installed List of installed Ollama model tags.
  /// @param role Desired model role.
  /// @return `ModelSelection` or an `Error` if no chat-capable model is available.
  [[nodiscard]] Result<ModelSelection> ResolveFromInstalled(
      const std::vector<std::string>& installed, ModelRole role) const;
};

/// High-level user prompt intent used to decide whether `svpp.evidence/1` context is needed.
enum class PromptIntent : uint8_t {
  kConversational,   ///< Greetings, meta-questions, or general conversation without evidence.
  kGeneralSv,        ///< General SystemVerilog / verification concept question.
  kSignalDebug,      ///< Query referencing a workspace signal or live simulation state.
  kXOriginDebug,     ///< Query investigating unknown (`X`) propagation or missing reset.
  kDriverConeDebug,  ///< Query tracing upstream drivers or causal fan-in cone.
  kDiffTriage,       ///< Query triaging trace divergence against a reference run.
};

/// Returns the canonical snake_case string name for a `PromptIntent` value.
/// @param intent Prompt intent enumerator.
/// @return Static string view naming `intent`.
[[nodiscard]] std::string_view PromptIntentName(PromptIntent intent) noexcept;

/// Workspace hints supplied to `ClassifyPromptIntent`.
struct PromptContext {
  std::vector<std::string> known_signals;  ///< Known hierarchical signal paths in the workspace.
  bool has_active_x = false;               ///< `true` if the active waveform contains X values.
  bool has_assertion_failure = false;  ///< `true` if the latest run recorded assertion failures.
  bool explicit_evidence_requested =
      false;  ///< `true` if the caller explicitly forced evidence attachment.
};

/// Classification outcome returned by `ClassifyPromptIntent`.
struct IntentClassification {
  PromptIntent intent = PromptIntent::kConversational;  ///< Classified prompt intent.
  bool attach_evidence = false;                 ///< `true` if bounded evidence should be attached.
  std::optional<std::string> mentioned_signal;  ///< Matched workspace signal path, if any.
  std::string reason;                           ///< Short human-readable classification rationale.
};

/// Classifies a natural-language user prompt to avoid dumping X-origin evidence on greetings
/// or general SystemVerilog / SV++ questions.
/// @param question User prompt text.
/// @param ctx Workspace signal and failure context.
/// @return `IntentClassification` describing intent, evidence attachment, and matched signal.
[[nodiscard]] IntentClassification ClassifyPromptIntent(std::string_view question,
                                                        const PromptContext& ctx);

/// Combined model selection, bounded evidence JSON, and LLM analysis returned by `AiCompanion`.
struct DiagnoseResult {
  ModelSelection selection;   ///< Resolved model metadata used for the request.
  std::string evidence_json;  ///< Bounded `svpp.evidence/1` JSON supplied to the prompt (if any).
  std::string analysis;       ///< Generated natural-language analysis text.
};

/// High-level local AI workflows grounded strictly in bounded `svpp.evidence/1` packets
/// when debugging, or concise conversational chat when evidence is not requested.
class AiCompanion {
 public:
  /// Constructs a companion bound to `endpoint` and `router`.
  /// @param endpoint Loopback Ollama endpoint configuration.
  /// @param router Model role router configuration.
  AiCompanion(OllamaEndpoint endpoint = {}, ModelRouter router = {});

  /// Probes local Ollama reachability and model availability.
  /// @param probe_timeout_ms Maximum probe wait in milliseconds.
  /// @return `OllamaHealth` snapshot.
  [[nodiscard]] OllamaHealth CheckHealth(uint32_t probe_timeout_ms = 1500) const;

  /// Runs a non-streaming root-cause diagnosis grounded in `pkt`.
  /// @param pkt Bounded simulation evidence packet.
  /// @param question Optional specific user question (defaults to root-cause identification).
  /// @param budget_bytes Maximum serialized JSON byte budget for `pkt`.
  /// @return `DiagnoseResult` or an `Error`.
  [[nodiscard]] Result<DiagnoseResult> DiagnoseFromEvidence(const wavedb::EvidencePacket& pkt,
                                                            std::string_view question = "",
                                                            size_t budget_bytes = 6144) const;

  /// Runs a streaming root-cause diagnosis grounded in `pkt`.
  /// @param pkt Bounded simulation evidence packet.
  /// @param question Optional specific user question.
  /// @param on_chunk Stream callback receiving incremental response chunks.
  /// @param cancel Optional atomic cancellation flag.
  /// @param budget_bytes Maximum serialized JSON byte budget for `pkt`.
  /// @return `DiagnoseResult` or an `Error`.
  [[nodiscard]] Result<DiagnoseResult> DiagnoseFromEvidenceStream(
      const wavedb::EvidencePacket& pkt, std::string_view question, const StreamCallback& on_chunk,
      const std::atomic<bool>* cancel = nullptr, size_t budget_bytes = 6144) const;

  /// Runs a conversational streaming chat turn without evidence packet attachment.
  /// @param question User question text.
  /// @param workspace_brief Short summary of the active workspace (or empty).
  /// @param on_chunk Stream callback receiving incremental response chunks.
  /// @param cancel Optional atomic cancellation flag.
  /// @return `DiagnoseResult` or an `Error`.
  [[nodiscard]] Result<DiagnoseResult> ChatStream(std::string_view question,
                                                  std::string_view workspace_brief,
                                                  const StreamCallback& on_chunk,
                                                  const std::atomic<bool>* cancel = nullptr) const;

  /// Triages the earliest divergence in a `diff_traces` evidence packet.
  /// @param diff_pkt Evidence packet generated by `WaveDb::DiffTraces`.
  /// @param budget_bytes Maximum serialized JSON byte budget for `diff_pkt`.
  /// @return `DiagnoseResult` or an `Error`.
  [[nodiscard]] Result<DiagnoseResult> TriageDivergence(const wavedb::EvidencePacket& diff_pkt,
                                                        size_t budget_bytes = 6144) const;

  /// Returns the underlying loopback `OllamaClient`.
  /// @return Const reference to the owned `OllamaClient`.
  [[nodiscard]] const OllamaClient& Client() const noexcept { return client_; }

  /// Returns the configured `ModelRouter`.
  /// @return Const reference to the owned `ModelRouter`.
  [[nodiscard]] const ModelRouter& Router() const noexcept { return router_; }

 private:
  OllamaClient client_;
  ModelRouter router_;
};

}  // namespace svpp::ai
