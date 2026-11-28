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
//   - `OllamaClient` : `GET /api/tags`, `POST /api/generate` (`stream: false`)
//   - `ModelRouter`  : routes `kFast` (`gemma3:12b`) & `kCoder` (`qwen2.5-coder:7b`)
//                      with automatic fallback against installed `/api/tags`
//   - `AiCompanion`  : evidence-grounded `DiagnoseFromEvidence`, `TriageDivergence`,
//                      and natural-language `PlanNlWaveQuery`
// =============================================================================

#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "svpp/base/error.hpp"
#include "svpp/wavedb/wavedb.hpp"

namespace svpp::ai {

inline constexpr std::string_view kDefaultFastModel = "gemma3:12b";
inline constexpr std::string_view kDefaultCoderModel = "qwen2.5-coder:7b";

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

/// Minimal loopback-only HTTP/1.1 client over POSIX TCP sockets (macOS + Linux).
class OllamaClient {
 public:
  explicit OllamaClient(OllamaEndpoint endpoint = {}) : endpoint_(std::move(endpoint)) {}

  /// Validates that `endpoint_.host` is strictly loopback (`127.0.0.1` or `localhost`).
  [[nodiscard]] Status ValidateLoopback() const;

  /// Lists installed local model tags via `GET /api/tags`.
  [[nodiscard]] Result<std::vector<std::string>> ListModels() const;

  /// Runs a single non-streaming completion via `POST /api/generate`.
  [[nodiscard]] Result<std::string> Generate(std::string_view model, std::string_view system_prompt,
                                             std::string_view user_prompt,
                                             uint32_t max_tokens = 512) const;

 private:
  [[nodiscard]] Result<std::string> RawHttpRequest(std::string_view method, std::string_view path,
                                                   std::string_view body) const;

  OllamaEndpoint endpoint_;
};

/// Resolves `kFast` / `kCoder` roles against installed Ollama models with fallback.
struct ModelRouter {
  std::optional<std::string> fast_override;
  std::optional<std::string> coder_override;

  [[nodiscard]] Result<ModelSelection> Resolve(const OllamaClient& client, ModelRole role) const;
};

struct DiagnoseResult {
  ModelSelection selection;
  std::string evidence_json;
  std::string analysis;
};

/// High-level local AI workflows grounded strictly in bounded `svpp.evidence/1` packets.
class AiCompanion {
 public:
  AiCompanion(OllamaEndpoint endpoint = {}, ModelRouter router = {});

  [[nodiscard]] Result<DiagnoseResult> DiagnoseFromEvidence(const wavedb::EvidencePacket& pkt,
                                                            std::string_view question = "",
                                                            size_t budget_bytes = 6144) const;

  [[nodiscard]] Result<DiagnoseResult> TriageDivergence(const wavedb::EvidencePacket& diff_pkt,
                                                        size_t budget_bytes = 6144) const;

  [[nodiscard]] const OllamaClient& Client() const noexcept { return client_; }
  [[nodiscard]] const ModelRouter& Router() const noexcept { return router_; }

 private:
  OllamaClient client_;
  ModelRouter router_;
};

}  // namespace svpp::ai
