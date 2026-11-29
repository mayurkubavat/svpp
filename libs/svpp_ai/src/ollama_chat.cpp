#include <fmt/format.h>
#include <poll.h>
#include <sys/socket.h>
#include <yyjson.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <string>
#include <string_view>
#include <utility>

#include "ollama_internal.hpp"
#include "svpp/ai/ollama.hpp"

namespace svpp::ai {

namespace {

std::string WriteValJson(yyjson_val* val) {
  if (val == nullptr) {
    return "{}";
  }
  if (yyjson_is_str(val)) {
    return {yyjson_get_str(val), yyjson_get_len(val)};
  }
  size_t len = 0;
  char* raw = yyjson_val_write(val, YYJSON_WRITE_NOFLAG, &len);
  std::string out(raw != nullptr ? raw : "{}", raw != nullptr ? len : 2u);
  std::free(raw);
  return out;
}

uint64_t GetU64Field(yyjson_val* obj, const char* key) {
  if (obj == nullptr || !yyjson_is_obj(obj)) {
    return 0u;
  }
  yyjson_val* v = yyjson_obj_get(obj, key);
  if (v == nullptr) {
    return 0u;
  }
  if (yyjson_is_uint(v)) {
    return yyjson_get_uint(v);
  }
  if (yyjson_is_sint(v) && yyjson_get_sint(v) >= 0) {
    return static_cast<uint64_t>(yyjson_get_sint(v));
  }
  return 0u;
}

void AppendToolCallsFromMessage(yyjson_val* msg_obj, std::vector<ChatToolCall>& out,
                                size_t& call_seq) {
  yyjson_val* tc_arr = yyjson_obj_get(msg_obj, "tool_calls");
  if (tc_arr == nullptr || !yyjson_is_arr(tc_arr)) {
    return;
  }
  size_t idx = 0;
  size_t max = 0;
  yyjson_val* item = nullptr;
  yyjson_arr_foreach(tc_arr, idx, max, item) {
    if (item == nullptr || !yyjson_is_obj(item)) {
      continue;
    }
    yyjson_val* fn = yyjson_obj_get(item, "function");
    if (fn == nullptr || !yyjson_is_obj(fn)) {
      continue;
    }
    yyjson_val* name_v = yyjson_obj_get(fn, "name");
    if (name_v == nullptr || !yyjson_is_str(name_v)) {
      continue;
    }
    ChatToolCall tc;
    if (yyjson_val* id_v = yyjson_obj_get(item, "id"); id_v != nullptr && yyjson_is_str(id_v)) {
      tc.id.assign(yyjson_get_str(id_v), yyjson_get_len(id_v));
    } else {
      ++call_seq;
      tc.id = fmt::format("call_{}", call_seq);
    }
    tc.name.assign(yyjson_get_str(name_v), yyjson_get_len(name_v));
    yyjson_val* args_v = yyjson_obj_get(fn, "arguments");
    tc.arguments_json = (args_v != nullptr) ? WriteValJson(args_v) : "{}";
    out.push_back(std::move(tc));
  }
}

}  // namespace

std::string OllamaClient::BuildChatRequestJson(const ChatRequest& req) {
  yyjson_mut_doc* doc = yyjson_mut_doc_new(nullptr);
  yyjson_mut_val* root = yyjson_mut_obj(doc);
  yyjson_mut_doc_set_root(doc, root);

  yyjson_mut_obj_add_strncpy(doc, root, "model", req.model.data(), req.model.size());

  // 1. Append-only `messages[]` array (`messages[0]` is the frozen static system prompt).
  yyjson_mut_val* msgs = yyjson_mut_arr(doc);
  for (const ChatMessage& m : req.messages) {
    yyjson_mut_val* mo = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_strncpy(doc, mo, "role", m.role.data(), m.role.size());
    yyjson_mut_obj_add_strncpy(doc, mo, "content", m.content.data(), m.content.size());
    if (!m.tool_name.empty()) {
      yyjson_mut_obj_add_strncpy(doc, mo, "tool_name", m.tool_name.data(), m.tool_name.size());
    }
    if (!m.tool_call_id.empty()) {
      yyjson_mut_obj_add_strncpy(doc, mo, "tool_call_id", m.tool_call_id.data(),
                                 m.tool_call_id.size());
    }
    if (!m.tool_calls.empty()) {
      yyjson_mut_val* tcs = yyjson_mut_arr(doc);
      for (const ChatToolCall& tc : m.tool_calls) {
        yyjson_mut_val* tco = yyjson_mut_obj(doc);
        if (!tc.id.empty()) {
          yyjson_mut_obj_add_strncpy(doc, tco, "id", tc.id.data(), tc.id.size());
        }
        yyjson_mut_obj_add_str(doc, tco, "type", "function");
        yyjson_mut_val* fno = yyjson_mut_obj(doc);
        yyjson_mut_obj_add_strncpy(doc, fno, "name", tc.name.data(), tc.name.size());
        if (yyjson_doc* adoc = yyjson_read(tc.arguments_json.data(), tc.arguments_json.size(), 0);
            adoc != nullptr) {
          yyjson_mut_obj_add_val(doc, fno, "arguments",
                                 yyjson_val_mut_copy(doc, yyjson_doc_get_root(adoc)));
          yyjson_doc_free(adoc);
        } else {
          yyjson_mut_obj_add_val(doc, fno, "arguments", yyjson_mut_obj(doc));
        }
        yyjson_mut_obj_add_val(doc, tco, "function", fno);
        yyjson_mut_arr_append(tcs, tco);
      }
      yyjson_mut_obj_add_val(doc, mo, "tool_calls", tcs);
    }
    yyjson_mut_arr_append(msgs, mo);
  }
  yyjson_mut_obj_add_val(doc, root, "messages", msgs);

  // 2. Fixed-order `tools[]` schema array (omitted completely if empty / fallback mode).
  if (!req.tools.empty()) {
    yyjson_mut_val* tools = yyjson_mut_arr(doc);
    for (const ChatToolSpec& ts : req.tools) {
      yyjson_mut_val* to = yyjson_mut_obj(doc);
      yyjson_mut_obj_add_str(doc, to, "type", "function");
      yyjson_mut_val* fn = yyjson_mut_obj(doc);
      yyjson_mut_obj_add_strncpy(doc, fn, "name", ts.name.data(), ts.name.size());
      yyjson_mut_obj_add_strncpy(doc, fn, "description", ts.description.data(),
                                 ts.description.size());
      if (yyjson_doc* pdoc = yyjson_read(ts.parameters_json.data(), ts.parameters_json.size(), 0);
          pdoc != nullptr) {
        yyjson_mut_obj_add_val(doc, fn, "parameters",
                               yyjson_val_mut_copy(doc, yyjson_doc_get_root(pdoc)));
        yyjson_doc_free(pdoc);
      } else {
        yyjson_mut_val* empty_p = yyjson_mut_obj(doc);
        yyjson_mut_obj_add_str(doc, empty_p, "type", "object");
        yyjson_mut_obj_add_val(doc, empty_p, "properties", yyjson_mut_obj(doc));
        yyjson_mut_obj_add_val(doc, fn, "parameters", empty_p);
      }
      yyjson_mut_obj_add_val(doc, to, "function", fn);
      yyjson_mut_arr_append(tools, to);
    }
    yyjson_mut_obj_add_val(doc, root, "tools", tools);
  }

  yyjson_mut_obj_add_bool(doc, root, "stream", req.stream);
  const std::string_view ka =
      req.keep_alive.empty() ? kDefaultKeepAlive : std::string_view(req.keep_alive);
  yyjson_mut_obj_add_strncpy(doc, root, "keep_alive", ka.data(), ka.size());

  yyjson_mut_val* opts = yyjson_mut_obj(doc);
  yyjson_mut_obj_add_uint(doc, opts, "num_predict", req.max_tokens);
  if (req.num_ctx.has_value() && *req.num_ctx >= 1024u) {
    yyjson_mut_obj_add_uint(doc, opts, "num_ctx", *req.num_ctx);
  }
  yyjson_mut_obj_add_val(doc, root, "options", opts);

  return detail::WriteMut(doc);
}

Result<ChatResponse> OllamaClient::ChatStream(const ChatRequest& req,
                                              const StreamCallback& on_chunk,
                                              const std::atomic<bool>* cancel) const {
  SVPP_RETURN_IF_ERROR(ValidateLoopback());
  const uint32_t idle_timeout_ms = std::max<uint32_t>(250u, endpoint_.timeout_ms);
  const std::string req_body = BuildChatRequestJson(req);

  SVPP_ASSIGN_OR_RETURN(int raw_fd,
                        detail::ConnectLoopback(endpoint_.port, idle_timeout_ms, cancel));
  detail::SocketGuard sock(raw_fd);

  const std::string http_req =
      detail::BuildHttpRequest("POST", "/api/chat", endpoint_.port, req_body);
  SVPP_RETURN_IF_ERROR(detail::SendAll(sock.fd, http_req, idle_timeout_ms, cancel));

  bool headers_parsed = false;
  bool is_chunked = false;
  bool saw_done = false;
  std::string raw_hdr_buf;
  detail::ChunkedDecoder chunked;
  std::string payload_buf;
  ChatResponse out;
  size_t call_seq = 0;

  auto process_lines = [&](bool flush_trailing) -> Status {
    while (true) {
      const size_t nl = payload_buf.find('\n');
      if (nl == std::string::npos && !flush_trailing) {
        break;
      }
      std::string line;
      if (nl != std::string::npos) {
        line = payload_buf.substr(0, nl);
        payload_buf.erase(0, nl + 1u);
      } else {
        line = std::move(payload_buf);
        payload_buf.clear();
      }
      while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) {
        line.pop_back();
      }
      if (line.empty()) {
        if (nl == std::string::npos) {
          break;
        }
        continue;
      }
      yyjson_doc* ldoc = yyjson_read(line.data(), line.size(), 0);
      if (ldoc == nullptr) {
        return std::unexpected(
            Error::Make(ErrorCode::kIo, "invalid NDJSON chunk from Ollama /api/chat"));
      }
      yyjson_val* root = yyjson_doc_get_root(ldoc);
      if (yyjson_val* err = yyjson_obj_get(root, "error"); err != nullptr && yyjson_is_str(err)) {
        std::string msg(yyjson_get_str(err), yyjson_get_len(err));
        yyjson_doc_free(ldoc);
        if (!req.tools.empty() && msg.find("does not support tools") != std::string::npos) {
          out.tools_rejected_400 = true;
          saw_done = true;
          return OkStatus();
        }
        return std::unexpected(Error::Make(ErrorCode::kIo, fmt::format("Ollama error: {}", msg)));
      }

      if (yyjson_val* msg = yyjson_obj_get(root, "message"); msg != nullptr && yyjson_is_obj(msg)) {
        if (yyjson_val* content = yyjson_obj_get(msg, "content");
            content != nullptr && yyjson_is_str(content)) {
          const std::string_view piece(yyjson_get_str(content), yyjson_get_len(content));
          if (!piece.empty()) {
            out.content.append(piece);
            if (on_chunk) {
              on_chunk(piece);
            }
          }
        }
        AppendToolCallsFromMessage(msg, out.tool_calls, call_seq);
      } else if (yyjson_val* resp = yyjson_obj_get(root, "response");
                 resp != nullptr && yyjson_is_str(resp)) {
        // Fallback compatibility with minimal mock servers emitting `/api/generate` chunks.
        const std::string_view piece(yyjson_get_str(resp), yyjson_get_len(resp));
        if (!piece.empty()) {
          out.content.append(piece);
          if (on_chunk) {
            on_chunk(piece);
          }
        }
      }

      if (yyjson_val* done = yyjson_obj_get(root, "done");
          done != nullptr && yyjson_is_bool(done) && yyjson_get_bool(done)) {
        out.metrics.prompt_eval_count = GetU64Field(root, "prompt_eval_count");
        out.metrics.prompt_eval_duration_ns = GetU64Field(root, "prompt_eval_duration");
        out.metrics.eval_count = GetU64Field(root, "eval_count");
        out.metrics.eval_duration_ns = GetU64Field(root, "eval_duration");
        out.metrics.prompt_eval_ms =
            static_cast<double>(out.metrics.prompt_eval_duration_ns) / 1'000'000.0;
        saw_done = true;
      }

      yyjson_doc_free(ldoc);
      if (saw_done || nl == std::string::npos) {
        break;
      }
    }
    return OkStatus();
  };

  std::array<char, 4096> buf{};
  auto last_activity = detail::Clock::now();
  while (!saw_done) {
    if (detail::IsCancelled(cancel)) {
      return std::unexpected(Error::Make(ErrorCode::kRuntime, "Ollama request cancelled"));
    }
    const auto now = detail::Clock::now();
    const auto idle_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(now - last_activity).count();
    if (std::cmp_greater_equal(idle_ms, idle_timeout_ms)) {
      return std::unexpected(
          Error::Make(ErrorCode::kTimeLimit, "timed out waiting for Ollama chat stream chunk"));
    }
    const int wait_ms =
        static_cast<int>(std::min<int64_t>(50, static_cast<int64_t>(idle_timeout_ms) - idle_ms));
    pollfd pfd{};
    pfd.fd = sock.fd;
    pfd.events = POLLIN;
    const int ready = ::poll(&pfd, 1, std::max(1, wait_ms));
    if (ready < 0) {
      if (errno == EINTR) {
        continue;
      }
      return std::unexpected(Error::Make(ErrorCode::kIo, "poll failed reading Ollama chat stream"));
    }
    if (ready == 0) {
      continue;
    }
    const ssize_t n = ::recv(sock.fd, buf.data(), buf.size(), 0);
    if (n < 0) {
      if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) {
        continue;
      }
      return std::unexpected(Error::Make(ErrorCode::kIo, "failed reading Ollama chat stream"));
    }
    if (n == 0) {
      break;
    }
    last_activity = detail::Clock::now();
    std::string_view incoming(buf.data(), static_cast<size_t>(n));
    if (!headers_parsed) {
      raw_hdr_buf.append(incoming);
      const size_t sep = raw_hdr_buf.find("\r\n\r\n");
      if (sep == std::string::npos) {
        continue;
      }
      const std::string_view hdrs(raw_hdr_buf.data(), sep);
      const int status_code = detail::ParseHttpStatusCode(hdrs);
      if (status_code == 400 && !req.tools.empty()) {
        out.tools_rejected_400 = true;
        return out;
      }
      SVPP_RETURN_IF_ERROR(detail::ValidateStatusLine(hdrs));
      is_chunked = detail::HasHeaderChunkedEncoding(hdrs);
      headers_parsed = true;
      incoming = std::string_view(raw_hdr_buf.data() + sep + 4u, raw_hdr_buf.size() - (sep + 4u));
    }
    if (!incoming.empty()) {
      if (is_chunked) {
        chunked.Feed(incoming, payload_buf);
      } else {
        payload_buf.append(incoming);
      }
      SVPP_RETURN_IF_ERROR(process_lines(false));
      if (is_chunked && chunked.Done()) {
        break;
      }
    }
  }

  if (!headers_parsed) {
    return std::unexpected(Error::Make(ErrorCode::kIo, "malformed HTTP response from Ollama"));
  }
  if (!out.tools_rejected_400) {
    SVPP_RETURN_IF_ERROR(process_lines(true));
  }
  return out;
}

}  // namespace svpp::ai
