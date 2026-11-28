#include "svpp/ai/ollama.hpp"

#include <arpa/inet.h>
#include <fmt/format.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>
#include <yyjson.h>

#include <algorithm>
#include <array>
#include <cstring>

namespace svpp::ai {

namespace {

std::string WriteMut(yyjson_mut_doc* doc) {
  size_t len = 0;
  char* raw = yyjson_mut_write(doc, YYJSON_WRITE_NOFLAG, &len);
  std::string out(raw != nullptr ? raw : "{}", raw != nullptr ? len : 2);
  std::free(raw);
  yyjson_mut_doc_free(doc);
  return out;
}

}  // namespace

Status OllamaClient::ValidateLoopback() const {
  if (endpoint_.host != "127.0.0.1" && endpoint_.host != "localhost") {
    return std::unexpected(
        Error::Make(ErrorCode::kInvalidOption,
                    fmt::format("refusing non-loopback Ollama host '{}' (loopback-only policy)",
                                endpoint_.host)));
  }
  return OkStatus();
}

Result<std::string> OllamaClient::RawHttpRequest(std::string_view method, std::string_view path,
                                                 std::string_view body) const {
  SVPP_RETURN_IF_ERROR(ValidateLoopback());

  const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
  if (fd < 0) {
    return std::unexpected(Error::Make(ErrorCode::kIo, "failed to create TCP socket"));
  }

  timeval tv{};
  tv.tv_sec = static_cast<decltype(tv.tv_sec)>(endpoint_.timeout_ms / 1000u);
  tv.tv_usec = static_cast<decltype(tv.tv_usec)>((endpoint_.timeout_ms % 1000u) * 1000u);
  (void)::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
  (void)::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_port = htons(endpoint_.port);
  addr.sin_addr.s_addr = ::inet_addr("127.0.0.1");

  if (::connect(fd, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) != 0) {
    ::close(fd);
    return std::unexpected(Error::Make(
        ErrorCode::kIo,
        fmt::format("failed to connect to local Ollama at 127.0.0.1:{}", endpoint_.port)));
  }

  std::string req = fmt::format(
      "{} {} HTTP/1.1\r\n"
      "Host: 127.0.0.1:{}\r\n"
      "Content-Type: application/json\r\n"
      "Content-Length: {}\r\n"
      "Connection: close\r\n"
      "\r\n",
      method, path, endpoint_.port, body.size());
  req.append(body);

  size_t sent = 0;
  while (sent < req.size()) {
    const ssize_t n = ::send(fd, req.data() + sent, req.size() - sent, 0);
    if (n <= 0) {
      ::close(fd);
      return std::unexpected(Error::Make(ErrorCode::kIo, "failed writing HTTP request to Ollama"));
    }
    sent += static_cast<size_t>(n);
  }

  std::string resp;
  std::array<char, 4096> buf{};
  while (true) {
    const ssize_t n = ::recv(fd, buf.data(), buf.size(), 0);
    if (n <= 0) {
      break;
    }
    resp.append(buf.data(), static_cast<size_t>(n));
  }
  ::close(fd);

  const size_t sep = resp.find("\r\n\r\n");
  if (sep == std::string::npos) {
    return std::unexpected(Error::Make(ErrorCode::kIo, "malformed HTTP response from Ollama"));
  }
  const std::string_view status_line(resp.data(), resp.find("\r\n"));
  if (status_line.find(" 200 ") == std::string_view::npos && !status_line.ends_with(" 200 OK")) {
    return std::unexpected(
        Error::Make(ErrorCode::kIo, fmt::format("Ollama HTTP error: {}", status_line)));
  }
  return resp.substr(sep + 4u);
}

Result<std::vector<std::string>> OllamaClient::ListModels() const {
  SVPP_ASSIGN_OR_RETURN(const std::string body, RawHttpRequest("GET", "/api/tags", ""));
  yyjson_doc* doc = yyjson_read(body.data(), body.size(), 0);
  if (doc == nullptr) {
    return std::unexpected(Error::Make(ErrorCode::kIo, "invalid JSON from Ollama /api/tags"));
  }
  std::vector<std::string> models;
  yyjson_val* root = yyjson_doc_get_root(doc);
  if (yyjson_val* arr = yyjson_obj_get(root, "models"); arr != nullptr && yyjson_is_arr(arr)) {
    size_t idx = 0;
    size_t max = 0;
    yyjson_val* item = nullptr;
    yyjson_arr_foreach(arr, idx, max, item) {
      if (yyjson_val* name = yyjson_obj_get(item, "name"); name != nullptr && yyjson_is_str(name)) {
        models.emplace_back(yyjson_get_str(name), yyjson_get_len(name));
      }
    }
  }
  yyjson_doc_free(doc);
  return models;
}

Result<std::string> OllamaClient::Generate(std::string_view model, std::string_view system_prompt,
                                           std::string_view user_prompt,
                                           uint32_t max_tokens) const {
  yyjson_mut_doc* doc = yyjson_mut_doc_new(nullptr);
  yyjson_mut_val* root = yyjson_mut_obj(doc);
  yyjson_mut_doc_set_root(doc, root);
  yyjson_mut_obj_add_strncpy(doc, root, "model", model.data(), model.size());
  yyjson_mut_obj_add_strncpy(doc, root, "system", system_prompt.data(), system_prompt.size());
  yyjson_mut_obj_add_strncpy(doc, root, "prompt", user_prompt.data(), user_prompt.size());
  yyjson_mut_obj_add_bool(doc, root, "stream", false);
  yyjson_mut_val* opts = yyjson_mut_obj(doc);
  yyjson_mut_obj_add_uint(doc, opts, "num_predict", max_tokens);
  yyjson_mut_obj_add_val(doc, root, "options", opts);

  const std::string req_body = WriteMut(doc);
  SVPP_ASSIGN_OR_RETURN(const std::string resp_body,
                        RawHttpRequest("POST", "/api/generate", req_body));

  yyjson_doc* rdoc = yyjson_read(resp_body.data(), resp_body.size(), 0);
  if (rdoc == nullptr) {
    return std::unexpected(Error::Make(ErrorCode::kIo, "invalid JSON from Ollama /api/generate"));
  }
  yyjson_val* rroot = yyjson_doc_get_root(rdoc);
  yyjson_val* rtext = yyjson_obj_get(rroot, "response");
  if (rtext == nullptr || !yyjson_is_str(rtext)) {
    yyjson_doc_free(rdoc);
    return std::unexpected(Error::Make(ErrorCode::kIo, "Ollama response missing 'response' field"));
  }
  std::string out(yyjson_get_str(rtext), yyjson_get_len(rtext));
  yyjson_doc_free(rdoc);
  return out;
}

Result<ModelSelection> ModelRouter::Resolve(const OllamaClient& client, ModelRole role) const {
  SVPP_ASSIGN_OR_RETURN(std::vector<std::string> installed, client.ListModels());
  if (installed.empty()) {
    return std::unexpected(Error::Make(ErrorCode::kRuntime, "no models installed in local Ollama"));
  }

  const std::string requested = (role == ModelRole::kFast)
                                    ? fast_override.value_or(std::string(kDefaultFastModel))
                                    : coder_override.value_or(std::string(kDefaultCoderModel));

  if (std::ranges::find(installed, requested) != installed.end()) {
    return ModelSelection{
        .role = role,
        .requested = requested,
        .resolved = requested,
        .fallback_used = false,
        .available_models = std::move(installed),
    };
  }

  // Fallback: prefer coder-like models for kCoder, gemma/llama for kFast, else first installed.
  std::string chosen = installed[0];
  for (const std::string& m : installed) {
    if (role == ModelRole::kCoder &&
        (m.find("coder") != std::string::npos || m.find("qwen") != std::string::npos)) {
      chosen = m;
      break;
    }
    if (role == ModelRole::kFast && m.find("gemma") != std::string::npos) {
      chosen = m;
      break;
    }
  }
  return ModelSelection{
      .role = role,
      .requested = requested,
      .resolved = std::move(chosen),
      .fallback_used = true,
      .available_models = std::move(installed),
  };
}

AiCompanion::AiCompanion(OllamaEndpoint endpoint, ModelRouter router)
    : client_(std::move(endpoint)), router_(std::move(router)) {}

Result<DiagnoseResult> AiCompanion::DiagnoseFromEvidence(const wavedb::EvidencePacket& pkt,
                                                         std::string_view question,
                                                         size_t budget_bytes) const {
  SVPP_ASSIGN_OR_RETURN(ModelSelection sel, router_.Resolve(client_, ModelRole::kCoder));
  const std::string ev_json = pkt.ToJson(budget_bytes);
  const std::string prompt = fmt::format(
      "Evidence Packet (`svpp.evidence/1`):\n{}\n\nQuestion: {}\n"
      "Cite exact signal paths, timestamps, and source_loc from the packet only.",
      ev_json, question.empty() ? "Identify the root cause." : question);
  SVPP_ASSIGN_OR_RETURN(
      std::string text,
      client_.Generate(sel.resolved,
                       "You are an expert IEEE 1800-2023 RTL/DV debugger. Ground every claim in "
                       "the provided svpp.evidence/1 JSON packet.",
                       prompt));
  return DiagnoseResult{
      .selection = std::move(sel),
      .evidence_json = ev_json,
      .analysis = std::move(text),
  };
}

Result<DiagnoseResult> AiCompanion::TriageDivergence(const wavedb::EvidencePacket& diff_pkt,
                                                     size_t budget_bytes) const {
  return DiagnoseFromEvidence(
      diff_pkt, "Classify the first divergence (t_div) and explain which signal diverged first.",
      budget_bytes);
}

}  // namespace svpp::ai
