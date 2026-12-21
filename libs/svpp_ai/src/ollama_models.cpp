/// @file ollama_models.cpp
/// @brief Local Ollama model inventory (`/api/tags`, `/api/ps`, `/api/show`), capability
///        inference, health probing, and case-insensitive chat-safe `ModelRouter` (`libs/svpp_ai`).

#include <fmt/format.h>
#include <yyjson.h>

#include <algorithm>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

#include "ollama_internal.hpp"
#include "svpp/ai/ollama.hpp"
#include "svpp/base/text_util.hpp"

namespace svpp::ai {

namespace {

std::unordered_set<std::string> ParsePsLoadedModels(std::string_view ps_body) {
  std::unordered_set<std::string> loaded;
  yyjson_doc* doc = yyjson_read(ps_body.data(), ps_body.size(), 0);
  if (doc == nullptr) {
    return loaded;
  }
  yyjson_val* root = yyjson_doc_get_root(doc);
  if (yyjson_val* arr = yyjson_obj_get(root, "models"); arr != nullptr && yyjson_is_arr(arr)) {
    size_t idx = 0;
    size_t max = 0;
    yyjson_val* item = nullptr;
    yyjson_arr_foreach(arr, idx, max, item) {
      if (yyjson_val* name = yyjson_obj_get(item, "name"); name != nullptr && yyjson_is_str(name)) {
        loaded.emplace(yyjson_get_str(name), yyjson_get_len(name));
      }
      if (yyjson_val* model = yyjson_obj_get(item, "model");
          model != nullptr && yyjson_is_str(model)) {
        loaded.emplace(yyjson_get_str(model), yyjson_get_len(model));
      }
    }
  }
  yyjson_doc_free(doc);
  return loaded;
}

}  // namespace

OllamaModelCapabilities OllamaClient::InferModelCapabilities(std::string_view model_name,
                                                             std::string_view family) {
  const std::string low = svpp::base::ToLowerAscii(model_name);
  const std::string fam = svpp::base::ToLowerAscii(family);

  OllamaModelCapabilities caps;
  caps.chat = true;

  const bool is_vl =
      low.find("vl") != std::string::npos || low.find("vision") != std::string::npos ||
      low.find("llava") != std::string::npos || low.find("moondream") != std::string::npos ||
      low.find("minicpm-v") != std::string::npos || fam.find("vl") != std::string::npos ||
      fam.find("clip") != std::string::npos;
  caps.vision = is_vl;

  const bool is_embed =
      low.find("embed") != std::string::npos || low.find("bge-") != std::string::npos;
  if (is_embed) {
    caps.chat = false;
    caps.tools = false;
    return caps;
  }

  // Known local models with native Ollama tool-calling templates.
  const bool strong_tool_family =
      low.find("qwen2.5") != std::string::npos || low.find("qwen3") != std::string::npos ||
      low.find("llama3.1") != std::string::npos || low.find("llama3.2") != std::string::npos ||
      low.find("llama3.3") != std::string::npos || low.find("mistral") != std::string::npos ||
      low.find("mixtral") != std::string::npos || low.find("firefunction") != std::string::npos ||
      low.find("command-r") != std::string::npos || low.find("deepseek-r1") != std::string::npos ||
      low.find("gpt-oss") != std::string::npos || low.find("granite3") != std::string::npos;

  // Vision-only / VL models generally lack reliable agent tool calling.
  if (is_vl) {
    caps.tools = false;
    caps.vision_only_warning = true;
    return caps;
  }

  // Gemma 2/3 and older models often reject `tools` on Ollama unless fine-tuned.
  if (low.find("gemma") != std::string::npos || low.find("phi3") != std::string::npos ||
      low.find("codellama") != std::string::npos) {
    caps.tools = false;
    return caps;
  }

  caps.tools = strong_tool_family;
  return caps;
}

Result<std::vector<OllamaModelInfo>> OllamaClient::ListModelInfos(
    const std::atomic<bool>* cancel, uint32_t timeout_override_ms) const {
  SVPP_ASSIGN_OR_RETURN(const std::string tags_body,
                        RawHttpRequest("GET", "/api/tags", "", cancel, timeout_override_ms));

  std::unordered_set<std::string> loaded_vram;
  const uint32_t ps_timeout =
      (timeout_override_ms > 0u) ? std::min<uint32_t>(timeout_override_ms, 600u) : 600u;
  if (auto ps_res = RawHttpRequest("GET", "/api/ps", "", cancel, ps_timeout); ps_res.has_value()) {
    loaded_vram = ParsePsLoadedModels(*ps_res);
  }

  yyjson_doc* doc = yyjson_read(tags_body.data(), tags_body.size(), 0);
  if (doc == nullptr) {
    return std::unexpected(Error::Make(ErrorCode::kIo, "invalid JSON from Ollama /api/tags"));
  }

  std::vector<OllamaModelInfo> infos;
  yyjson_val* root = yyjson_doc_get_root(doc);
  if (yyjson_val* arr = yyjson_obj_get(root, "models"); arr != nullptr && yyjson_is_arr(arr)) {
    size_t idx = 0;
    size_t max = 0;
    yyjson_val* item = nullptr;
    yyjson_arr_foreach(arr, idx, max, item) {
      yyjson_val* name = yyjson_obj_get(item, "name");
      if (name == nullptr || !yyjson_is_str(name)) {
        continue;
      }
      OllamaModelInfo info;
      info.name.assign(yyjson_get_str(name), yyjson_get_len(name));
      if (yyjson_val* sz = yyjson_obj_get(item, "size"); sz != nullptr && yyjson_is_uint(sz)) {
        info.size_bytes = yyjson_get_uint(sz);
      }
      if (yyjson_val* det = yyjson_obj_get(item, "details"); det != nullptr && yyjson_is_obj(det)) {
        if (yyjson_val* ps = yyjson_obj_get(det, "parameter_size");
            ps != nullptr && yyjson_is_str(ps)) {
          info.parameter_size.assign(yyjson_get_str(ps), yyjson_get_len(ps));
        }
        if (yyjson_val* ql = yyjson_obj_get(det, "quantization_level");
            ql != nullptr && yyjson_is_str(ql)) {
          info.quantization.assign(yyjson_get_str(ql), yyjson_get_len(ql));
        }
        if (yyjson_val* fam = yyjson_obj_get(det, "family"); fam != nullptr && yyjson_is_str(fam)) {
          info.family.assign(yyjson_get_str(fam), yyjson_get_len(fam));
        }
      }
      info.loaded_in_vram = loaded_vram.contains(info.name);
      info.capabilities = InferModelCapabilities(info.name, info.family);
      infos.push_back(std::move(info));
    }
  }
  yyjson_doc_free(doc);
  return infos;
}

uint32_t OllamaClient::QueryModelContextLength(std::string_view model,
                                               const std::atomic<bool>* cancel) const {
  if (model.empty()) {
    return kDefaultContextLength;
  }
  yyjson_mut_doc* doc = yyjson_mut_doc_new(nullptr);
  yyjson_mut_val* root = yyjson_mut_obj(doc);
  yyjson_mut_doc_set_root(doc, root);
  yyjson_mut_obj_add_strncpy(doc, root, "model", model.data(), model.size());
  const std::string body = detail::WriteMut(doc);

  auto resp = RawHttpRequest("POST", "/api/show", body, cancel, 700u);
  if (!resp.has_value()) {
    return kDefaultContextLength;
  }
  yyjson_doc* rdoc = yyjson_read(resp->data(), resp->size(), 0);
  if (rdoc == nullptr) {
    return kDefaultContextLength;
  }
  uint32_t ctx = kDefaultContextLength;
  yyjson_val* rroot = yyjson_doc_get_root(rdoc);
  if (yyjson_val* mi = yyjson_obj_get(rroot, "model_info"); mi != nullptr && yyjson_is_obj(mi)) {
    yyjson_obj_iter iter = yyjson_obj_iter_with(mi);
    yyjson_val* key = nullptr;
    while ((key = yyjson_obj_iter_next(&iter)) != nullptr) {
      const std::string_view ksv(yyjson_get_str(key), yyjson_get_len(key));
      if (ksv.ends_with(".context_length")) {
        yyjson_val* val = yyjson_obj_iter_get_val(key);
        if (val != nullptr && yyjson_is_uint(val) && yyjson_get_uint(val) >= 1024u) {
          ctx = static_cast<uint32_t>(std::min<uint64_t>(yyjson_get_uint(val), 1048576u));
          break;
        }
      }
    }
  }
  yyjson_doc_free(rdoc);
  return ctx;
}

Result<std::vector<std::string>> OllamaClient::ListModels(const std::atomic<bool>* cancel) const {
  SVPP_ASSIGN_OR_RETURN(const std::string body, RawHttpRequest("GET", "/api/tags", "", cancel));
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

OllamaHealth OllamaClient::ProbeHealth(const ModelRouter& router, uint32_t probe_timeout_ms) const {
  OllamaHealth health;
  health.host = endpoint_.host;
  health.port = endpoint_.port;
  if (auto lb = ValidateLoopback(); !lb.has_value()) {
    health.error = lb.error().message;
    return health;
  }

  const uint32_t eff_ms = std::min<uint32_t>(std::max<uint32_t>(150u, probe_timeout_ms),
                                             std::max<uint32_t>(150u, endpoint_.timeout_ms));
  auto infos_res = ListModelInfos(nullptr, eff_ms);
  if (!infos_res.has_value()) {
    health.error = infos_res.error().message;
    return health;
  }

  health.model_infos = std::move(*infos_res);
  health.models.reserve(health.model_infos.size());
  for (const OllamaModelInfo& info : health.model_infos) {
    health.models.push_back(info.name);
  }
  health.reachable = true;
  if (!health.models.empty()) {
    if (auto fast = router.ResolveFromInstalled(health.models, ModelRole::kFast);
        fast.has_value()) {
      health.fast_model = fast->resolved;
    }
    if (auto coder = router.ResolveFromInstalled(health.models, ModelRole::kCoder);
        coder.has_value()) {
      health.coder_model = coder->resolved;
    }
  } else {
    health.error = "Ollama reachable, but no local models are installed";
  }
  return health;
}

Result<ModelSelection> ModelRouter::ResolveFromInstalled(const std::vector<std::string>& installed,
                                                         ModelRole role) const {
  if (installed.empty()) {
    return std::unexpected(Error::Make(ErrorCode::kRuntime, "no models installed in local Ollama"));
  }

  const std::string requested = (role == ModelRole::kFast)
                                    ? fast_override.value_or(std::string(kDefaultFastModel))
                                    : coder_override.value_or(std::string(kDefaultCoderModel));
  const std::string requested_low = svpp::base::ToLowerAscii(requested);

  // 1. Exact or case-insensitive match for the requested model tag.
  for (const std::string& m : installed) {
    if (m == requested || svpp::base::ToLowerAscii(m) == requested_low) {
      return ModelSelection{
          .role = role,
          .requested = requested,
          .resolved = m,
          .fallback_used = false,
          .available_models = installed,
      };
    }
  }

  // 2. Fallback among chat-capable models only (skip embedding-only models).
  std::optional<std::string> first_chat;
  std::optional<std::string> preferred;
  for (const std::string& m : installed) {
    const auto caps = OllamaClient::InferModelCapabilities(m);
    if (!caps.chat) {
      continue;
    }
    if (!first_chat.has_value()) {
      first_chat = m;
    }
    const std::string low = svpp::base::ToLowerAscii(m);
    if (role == ModelRole::kCoder && caps.tools &&
        (low.find("coder") != std::string::npos || low.find("qwen") != std::string::npos)) {
      preferred = m;
      break;
    }
    if (role == ModelRole::kFast && low.find("gemma") != std::string::npos) {
      preferred = m;
      break;
    }
  }

  if (!preferred.has_value() && !first_chat.has_value()) {
    return std::unexpected(
        Error::Make(ErrorCode::kRuntime, "no chat-capable models installed in local Ollama"));
  }

  return ModelSelection{
      .role = role,
      .requested = requested,
      .resolved = preferred.has_value() ? std::move(*preferred) : std::move(*first_chat),
      .fallback_used = true,
      .available_models = installed,
  };
}

Result<ModelSelection> ModelRouter::Resolve(const OllamaClient& client, ModelRole role,
                                            const std::atomic<bool>* cancel) const {
  SVPP_ASSIGN_OR_RETURN(std::vector<std::string> installed, client.ListModels(cancel));
  return ResolveFromInstalled(installed, role);
}

}  // namespace svpp::ai
