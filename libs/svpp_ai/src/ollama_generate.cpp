/// @file ollama_generate.cpp
/// @brief Single-turn `/api/generate` completion and streaming NDJSON client (`libs/svpp_ai`).

#include <fmt/format.h>
#include <yyjson.h>

#include <string>
#include <string_view>

#include "ollama_internal.hpp"
#include "svpp/ai/ollama.hpp"

namespace svpp::ai {

namespace {

std::string BuildGenerateBody(std::string_view model, std::string_view system_prompt,
                              std::string_view user_prompt, bool stream, uint32_t max_tokens) {
  yyjson_mut_doc* doc = yyjson_mut_doc_new(nullptr);
  yyjson_mut_val* root = yyjson_mut_obj(doc);
  yyjson_mut_doc_set_root(doc, root);
  yyjson_mut_obj_add_strncpy(doc, root, "model", model.data(), model.size());
  yyjson_mut_obj_add_strncpy(doc, root, "system", system_prompt.data(), system_prompt.size());
  yyjson_mut_obj_add_strncpy(doc, root, "prompt", user_prompt.data(), user_prompt.size());
  yyjson_mut_obj_add_bool(doc, root, "stream", stream);
  yyjson_mut_obj_add_strncpy(doc, root, "keep_alive", kDefaultKeepAlive.data(),
                             kDefaultKeepAlive.size());
  yyjson_mut_val* opts = yyjson_mut_obj(doc);
  yyjson_mut_obj_add_uint(doc, opts, "num_predict", max_tokens);
  yyjson_mut_obj_add_val(doc, root, "options", opts);
  return detail::WriteMut(doc);
}

}  // namespace

Result<std::string> OllamaClient::Generate(std::string_view model, std::string_view system_prompt,
                                           std::string_view user_prompt, uint32_t max_tokens,
                                           const std::atomic<bool>* cancel) const {
  const std::string req_body =
      BuildGenerateBody(model, system_prompt, user_prompt, false, max_tokens);
  SVPP_ASSIGN_OR_RETURN(const std::string resp_body,
                        RawHttpRequest("POST", "/api/generate", req_body, cancel));

  yyjson_doc* rdoc = yyjson_read(resp_body.data(), resp_body.size(), 0);
  if (rdoc == nullptr) {
    return std::unexpected(Error::Make(ErrorCode::kIo, "invalid JSON from Ollama /api/generate"));
  }
  yyjson_val* rroot = yyjson_doc_get_root(rdoc);
  if (yyjson_val* err = yyjson_obj_get(rroot, "error"); err != nullptr && yyjson_is_str(err)) {
    std::string msg(yyjson_get_str(err), yyjson_get_len(err));
    yyjson_doc_free(rdoc);
    return std::unexpected(Error::Make(ErrorCode::kIo, fmt::format("Ollama error: {}", msg)));
  }
  yyjson_val* rtext = yyjson_obj_get(rroot, "response");
  if (rtext == nullptr || !yyjson_is_str(rtext)) {
    yyjson_doc_free(rdoc);
    return std::unexpected(Error::Make(ErrorCode::kIo, "Ollama response missing 'response' field"));
  }
  std::string out(yyjson_get_str(rtext), yyjson_get_len(rtext));
  yyjson_doc_free(rdoc);
  return out;
}

Result<std::string> OllamaClient::GenerateStream(
    std::string_view model, std::string_view system_prompt, std::string_view user_prompt,
    const StreamCallback& on_chunk, const std::atomic<bool>* cancel, uint32_t max_tokens) const {
  SVPP_RETURN_IF_ERROR(ValidateLoopback());
  const std::string req_body =
      BuildGenerateBody(model, system_prompt, user_prompt, true, max_tokens);
  std::string accumulated;

  auto on_line = [&](std::string_view line, bool& saw_done) -> Status {
    yyjson_doc* ldoc = yyjson_read(line.data(), line.size(), 0);
    if (ldoc == nullptr) {
      return std::unexpected(
          Error::Make(ErrorCode::kIo, "invalid NDJSON chunk from Ollama /api/generate"));
    }
    yyjson_val* root = yyjson_doc_get_root(ldoc);
    if (yyjson_val* err = yyjson_obj_get(root, "error"); err != nullptr && yyjson_is_str(err)) {
      std::string msg(yyjson_get_str(err), yyjson_get_len(err));
      yyjson_doc_free(ldoc);
      return std::unexpected(Error::Make(ErrorCode::kIo, fmt::format("Ollama error: {}", msg)));
    }
    if (yyjson_val* resp = yyjson_obj_get(root, "response");
        resp != nullptr && yyjson_is_str(resp)) {
      const std::string_view piece(yyjson_get_str(resp), yyjson_get_len(resp));
      if (!piece.empty()) {
        accumulated.append(piece);
        if (on_chunk) {
          on_chunk(piece);
        }
      }
    }
    if (yyjson_val* done = yyjson_obj_get(root, "done");
        done != nullptr && yyjson_is_bool(done) && yyjson_get_bool(done)) {
      saw_done = true;
    }
    yyjson_doc_free(ldoc);
    return OkStatus();
  };

  SVPP_RETURN_IF_ERROR(detail::StreamNdjsonPost(endpoint_, "/api/generate", req_body, cancel, {},
                                                on_line, "Ollama stream chunk"));
  return accumulated;
}

}  // namespace svpp::ai
