// =============================================================================
// svpp/ai/ollama.hpp — Loopback-Only Local Ollama Companion (`libs/svpp_ai`)
// =============================================================================
//
// HOW THIS MODULE WORKS
// ---------------------
// Isolated optional companion library (kept strictly outside `svpp_base`,
// `svpp_lang`, `svpp_ir`, `svpp_frontend`, `svpp_sim`, `svpp_wavedb`, `svpp_query`,
// and `svpp_mcp`). Talks ONLY to loopback (`127.0.0.1` / `localhost`) Ollama
// over raw POSIX sockets (macOS + Linux, zero libcurl/OpenSSL, `-fno-exceptions`):
//   - `OllamaClient` : `GET /api/tags`, `GET /api/ps`, `POST /api/show`,
//                      `POST /api/chat` (stateful multi-turn streaming NDJSON +
//                      native tool calling + KV-cache metrics + `keep_alive`),
//                      `POST /api/generate`, and `ProbeHealth`
//   - `ModelRouter`  : routes `kFast` (`gemma3:12b`) & `kCoder` (`qwen2.5-coder:7b`)
//                      with automatic fallback against installed `/api/tags`
//   - `ClassifyPromptIntent`: distinguishes conversational / general SV prompts
//                      from targeted debug / signal / X-origin / cone queries
//   - `AiCompanion`  : evidence-grounded `DiagnoseFromEvidence*`, `TriageDivergence`,
//                      and conversational `ChatStream`
// =============================================================================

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

namespace svpp::ai {

inline constexpr std::string_view kDefaultFastModel = "gemma3:12b";
inline constexpr std::string_view kDefaultCoderModel = "qwen2.5-coder:7b";
inline constexpr std::string_view kDefaultKeepAlive = "60m";
inline constexpr uint32_t kDefaultContextLength = 32768u;

enum class ModelRole : uint8_t {
  kFast,
  kCoder,
};

struct ModelSelection {
  ModelRole role = ModelRole::kFast;
  std::string requested;
  std::string resolved;
  bool fallback_used = false;
  std::vector<std::string> available_models;
};

struct OllamaEndpoint {
  std::string host = "127.0.0.1";
  uint16_t port = 11434;
  uint32_t timeout_ms = 5000;
};

struct OllamaModelCapabilities {
  bool tools = true;
  bool chat = true;
  bool vision = false;
  bool vision_only_warning = false;
};

struct OllamaModelInfo {
  std::string name;
  uint64_t size_bytes = 0;
  std::string parameter_size;
  std::string quantization;
  std::string family;
  bool loaded_in_vram = false;
  uint32_t context_length = kDefaultContextLength;
  OllamaModelCapabilities capabilities;
};

struct OllamaHealth {
  bool reachable = false;
  std::string host = "127.0.0.1";
  uint16_t port = 11434;
  std::vector<std::string> models;
  std::vector<OllamaModelInfo> model_infos;
  std::optional<std::string> fast_model;
  std::optional<std::string> coder_model;
  std::string error;
};

/// Single native tool invocation returned by Ollama `/api/chat`.
struct ChatToolCall {
  std::string id;
  std::string name;
  std::string arguments_json;
};

/// Single message entry in an append-only `/api/chat` conversation history.
struct ChatMessage {
  std::string role;  ///< "system" | "user" | "assistant" | "tool"
  std::string content;
  std::string tool_name;
  std::string tool_call_id;
  std::vector<ChatToolCall> tool_calls;
};

/// Compact OpenAI/Ollama-compatible tool schema passed in fixed order inside `tools[]`.
struct ChatToolSpec {
  std::string name;
  std::string description;
  std::string parameters_json;  ///< Raw JSON object string for `function.parameters`
};

/// KV-cache and context-window telemetry parsed from Ollama's final NDJSON chunk.
struct ChatMetrics {
  uint64_t prompt_eval_count = 0;
  uint64_t prompt_eval_duration_ns = 0;
  uint64_t eval_count = 0;
  uint64_t eval_duration_ns = 0;
  uint32_t context_length = kDefaultContextLength;
  double context_pct = 0.0;
  double prompt_eval_ms = 0.0;
  bool kv_cache_likely_hit = false;
  bool auto_compact_recommended = false;
};

/// Multi-turn `/api/chat` request payload.
struct ChatRequest {
  std::string model;
  std::vector<ChatMessage> messages;
  std::vector<ChatToolSpec> tools;
  std::string keep_alive = std::string(kDefaultKeepAlive);
  uint32_t max_tokens = 1024;
  std::optional<uint32_t> num_ctx;
  bool stream = true;
};

/// Parsed result of a single `/api/chat` round (assistant text and/or tool calls + metrics).
struct ChatResponse {
  std::string content;
  std::vector<ChatToolCall> tool_calls;
  ChatMetrics metrics;
  bool tools_rejected_400 = false;
};

/// Callback invoked for each streamed text delta returned by Ollama.
using StreamCallback = std::function<void(std::string_view chunk)>;

struct ModelRouter;

/// Minimal loopback-only HTTP/1.1 client over POSIX TCP sockets (macOS + Linux).
class OllamaClient {
 public:
  explicit OllamaClient(OllamaEndpoint endpoint = {}) : endpoint_(std::move(endpoint)) {}

  /// Validates that `endpoint_.host` is strictly loopback (`127.0.0.1` or `localhost`).
  [[nodiscard]] Status ValidateLoopback() const;

  /// Lists installed local model tags via `GET /api/tags`.
  [[nodiscard]] Result<std::vector<std::string>> ListModels(
      const std::atomic<bool>* cancel = nullptr) const;

  /// Lists installed models (`GET /api/tags`), currently VRAM-loaded status (`GET /api/ps`),
  /// and inferred capability hints (`tools`, `chat`, `vision`).
  [[nodiscard]] Result<std::vector<OllamaModelInfo>> ListModelInfos(
      const std::atomic<bool>* cancel = nullptr, uint32_t timeout_override_ms = 0) const;

  /// Best-effort context window query (`POST /api/show`), returning `kDefaultContextLength`
  /// when unavailable.
  [[nodiscard]] uint32_t QueryModelContextLength(std::string_view model,
                                                 const std::atomic<bool>* cancel = nullptr) const;

  /// Probes local Ollama reachability, installed/VRAM models, and default fast/coder models.
  [[nodiscard]] OllamaHealth ProbeHealth(const ModelRouter& router,
                                         uint32_t probe_timeout_ms = 1500) const;

  /// Infers local model capabilities (`tools`, `chat`, `vision`, `vision_only_warning`).
  [[nodiscard]] static OllamaModelCapabilities InferModelCapabilities(std::string_view model_name,
                                                                      std::string_view family = "");

  /// Serializes a `/api/chat` request body deterministically (preserving exact prefix bytes
  /// for KV-cache hits across append-only multi-turn conversations).
  [[nodiscard]] static std::string BuildChatRequestJson(const ChatRequest& req);

  /// Runs a streaming multi-turn chat round via `POST /api/chat`.
  /// When Ollama returns HTTP 400 and `req.tools` is non-empty, returns a `ChatResponse`
  /// with `tools_rejected_400 = true` so callers can seamlessly retry without `tools`.
  [[nodiscard]] Result<ChatResponse> ChatStream(const ChatRequest& req,
                                                const StreamCallback& on_chunk,
                                                const std::atomic<bool>* cancel = nullptr) const;

  /// Runs a single non-streaming completion via `POST /api/generate`.
  [[nodiscard]] Result<std::string> Generate(std::string_view model, std::string_view system_prompt,
                                             std::string_view user_prompt,
                                             uint32_t max_tokens = 512,
                                             const std::atomic<bool>* cancel = nullptr) const;

  /// Runs a streaming completion via `POST /api/generate` (`stream: true`), invoking
  /// `on_chunk` incrementally as NDJSON chunks arrive and respecting `cancel`.
  [[nodiscard]] Result<std::string> GenerateStream(std::string_view model,
                                                   std::string_view system_prompt,
                                                   std::string_view user_prompt,
                                                   const StreamCallback& on_chunk,
                                                   const std::atomic<bool>* cancel = nullptr,
                                                   uint32_t max_tokens = 512) const;

  [[nodiscard]] const OllamaEndpoint& Endpoint() const noexcept { return endpoint_; }

 private:
  [[nodiscard]] Result<std::string> RawHttpRequest(std::string_view method, std::string_view path,
                                                   std::string_view body,
                                                   const std::atomic<bool>* cancel,
                                                   uint32_t timeout_override_ms = 0) const;

  OllamaEndpoint endpoint_;
};

/// Resolves `kFast` / `kCoder` roles against installed Ollama models with fallback.
struct ModelRouter {
  std::optional<std::string> fast_override;
  std::optional<std::string> coder_override;

  [[nodiscard]] Result<ModelSelection> Resolve(const OllamaClient& client, ModelRole role,
                                               const std::atomic<bool>* cancel = nullptr) const;

  [[nodiscard]] Result<ModelSelection> ResolveFromInstalled(
      const std::vector<std::string>& installed, ModelRole role) const;
};

/// High-level user prompt intent used to decide whether `svpp.evidence/1` context is needed.
enum class PromptIntent : uint8_t {
  kConversational,
  kGeneralSv,
  kSignalDebug,
  kXOriginDebug,
  kDriverConeDebug,
  kDiffTriage,
};

[[nodiscard]] std::string_view PromptIntentName(PromptIntent intent) noexcept;

struct PromptContext {
  std::vector<std::string> known_signals;
  bool has_active_x = false;
  bool has_assertion_failure = false;
  bool explicit_evidence_requested = false;
};

struct IntentClassification {
  PromptIntent intent = PromptIntent::kConversational;
  bool attach_evidence = false;
  std::optional<std::string> mentioned_signal;
  std::string reason;
};

/// Classifies a natural-language user prompt to avoid dumping X-origin evidence on greetings
/// or general SystemVerilog / SV++ questions.
[[nodiscard]] IntentClassification ClassifyPromptIntent(std::string_view question,
                                                        const PromptContext& ctx);

struct DiagnoseResult {
  ModelSelection selection;
  std::string evidence_json;
  std::string analysis;
};

/// High-level local AI workflows grounded strictly in bounded `svpp.evidence/1` packets
/// when debugging, or concise conversational chat when evidence is not requested.
class AiCompanion {
 public:
  AiCompanion(OllamaEndpoint endpoint = {}, ModelRouter router = {});

  [[nodiscard]] OllamaHealth CheckHealth(uint32_t probe_timeout_ms = 1500) const;

  [[nodiscard]] Result<DiagnoseResult> DiagnoseFromEvidence(const wavedb::EvidencePacket& pkt,
                                                            std::string_view question = "",
                                                            size_t budget_bytes = 6144) const;

  [[nodiscard]] Result<DiagnoseResult> DiagnoseFromEvidenceStream(
      const wavedb::EvidencePacket& pkt, std::string_view question, const StreamCallback& on_chunk,
      const std::atomic<bool>* cancel = nullptr, size_t budget_bytes = 6144) const;

  [[nodiscard]] Result<DiagnoseResult> ChatStream(std::string_view question,
                                                  std::string_view workspace_brief,
                                                  const StreamCallback& on_chunk,
                                                  const std::atomic<bool>* cancel = nullptr) const;

  [[nodiscard]] Result<DiagnoseResult> TriageDivergence(const wavedb::EvidencePacket& diff_pkt,
                                                        size_t budget_bytes = 6144) const;

  [[nodiscard]] const OllamaClient& Client() const noexcept { return client_; }
  [[nodiscard]] const ModelRouter& Router() const noexcept { return router_; }

 private:
  OllamaClient client_;
  ModelRouter router_;
};

}  // namespace svpp::ai
