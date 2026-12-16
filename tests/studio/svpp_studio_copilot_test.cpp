/// @file svpp_studio_copilot_test.cpp
/// @brief Multi-turn Ollama `/api/chat` KV-cache prefix preservation, `keep_alive`,
///        9-tool loop + SSE streaming, `Ask` vs `Agent` HITL gating, HTTP 400 tools
///        fallback, `/compact` compaction, and live `/api/tags` + `/api/ps` model
///        discovery & selection tests for SV++ Studio Copilot.

#include <arpa/inet.h>
#include <gtest/gtest.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>
#include <yyjson.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <mutex>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "copilot_tools.hpp"
#include "driver_server.hpp"
#include "studio_controller.hpp"
#include "svpp/ai/chat_session.hpp"
#include "svpp/ai/ollama.hpp"

namespace {

using Clock = std::chrono::steady_clock;

constexpr int kSendFlags =
#ifdef MSG_NOSIGNAL
    MSG_NOSIGNAL;
#else
    0;
#endif

std::string HttpRequest(uint16_t port, std::string_view method, std::string_view path,
                        std::string_view body = "", std::string_view token = "") {
  const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
  if (fd < 0) {
    return {};
  }
  timeval tv{};
  tv.tv_sec = 5;
  (void)::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
  (void)::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
#ifdef SO_NOSIGPIPE
  int nosig = 1;
  (void)::setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &nosig, sizeof(nosig));
#endif
  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_port = htons(port);
  addr.sin_addr.s_addr = ::inet_addr("127.0.0.1");
  if (::connect(fd, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) != 0) {
    ::close(fd);
    return {};
  }
  std::string req;
  req += std::string(method) + " " + std::string(path) + " HTTP/1.1\r\n";
  req += "Host: 127.0.0.1:" + std::to_string(port) + "\r\n";
  if (!token.empty()) {
    req += "X-SVPP-Token: " + std::string(token) + "\r\n";
  }
  req += "Content-Type: application/json\r\n";
  req += "Content-Length: " + std::to_string(body.size()) + "\r\n";
  req += "Connection: close\r\n\r\n";
  req += body;
  (void)::send(fd, req.data(), req.size(), kSendFlags);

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
  return resp;
}

std::string WriteJsonVal(yyjson_val* v) {
  if (v == nullptr) {
    return {};
  }
  size_t len = 0;
  char* raw = yyjson_val_write(v, YYJSON_WRITE_NOFLAG, &len);
  std::string out(raw != nullptr ? raw : "", raw != nullptr ? len : 0u);
  std::free(raw);
  return out;
}

bool ReadSseUntil(int fd, std::string& accum, std::string_view needle, uint32_t timeout_ms) {
  const auto deadline = Clock::now() + std::chrono::milliseconds(timeout_ms);
  std::array<char, 4096> buf{};
  while (accum.find(needle) == std::string::npos) {
    const auto now = Clock::now();
    if (now >= deadline) {
      return false;
    }
    const auto rem_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();
    pollfd pfd{};
    pfd.fd = fd;
    pfd.events = POLLIN;
    const int ready =
        ::poll(&pfd, 1, static_cast<int>(std::min<int64_t>(50, std::max<int64_t>(1, rem_ms))));
    if (ready <= 0) {
      continue;
    }
    const ssize_t n = ::recv(fd, buf.data(), buf.size(), 0);
    if (n <= 0) {
      return accum.find(needle) != std::string::npos;
    }
    accum.append(buf.data(), static_cast<size_t>(n));
  }
  return true;
}

/// Configurable loopback mock Ollama server supporting `/api/tags`, `/api/ps`, `/api/show`,
/// and multi-turn `/api/chat` with scripted tool calls, metrics, and HTTP 400 tools rejection.
class MockChatOllamaServer {
 public:
  struct Config {
    bool reject_tools_400 = false;
    std::string first_round_tool_call_name;
    std::string first_round_tool_call_args = "{}";
    std::string reply_text = "Synthesized answer from Copilot.";
    uint64_t prompt_eval_count = 128;
    uint64_t prompt_eval_duration = 55'000'000;
    uint64_t eval_count = 42;
    uint64_t eval_duration = 120'000'000;
  };

  explicit MockChatOllamaServer(Config cfg) : cfg_(std::move(cfg)) {}
  ~MockChatOllamaServer() { Stop(); }

  bool Start() {
    listen_fd_ = ::socket(AF_INET, SOCK_STREAM, 0);
    if (listen_fd_ < 0) {
      return false;
    }
    int reuse = 1;
    (void)::setsockopt(listen_fd_, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = 0;
    addr.sin_addr.s_addr = ::inet_addr("127.0.0.1");
    if (::bind(listen_fd_, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) != 0 ||
        ::listen(listen_fd_, 16) != 0) {
      ::close(listen_fd_);
      listen_fd_ = -1;
      return false;
    }
    sockaddr_in bound{};
    socklen_t blen = sizeof(bound);
    if (::getsockname(listen_fd_, reinterpret_cast<sockaddr*>(&bound), &blen) != 0) {
      ::close(listen_fd_);
      listen_fd_ = -1;
      return false;
    }
    port_ = ntohs(bound.sin_port);
    running_.store(true, std::memory_order_release);
    thread_ = std::thread([this]() { ServeLoop(); });
    return true;
  }

  void Stop() {
    if (!running_.exchange(false, std::memory_order_acq_rel)) {
      return;
    }
    if (thread_.joinable()) {
      thread_.join();
    }
    if (listen_fd_ >= 0) {
      ::close(listen_fd_);
      listen_fd_ = -1;
    }
  }

  void SetConfig(Config cfg) {
    const std::scoped_lock lk(mu_);
    cfg_ = std::move(cfg);
    tool_emitted_ = false;
  }

  [[nodiscard]] uint16_t Port() const noexcept { return port_; }

  [[nodiscard]] std::vector<std::string> RecordedChatBodies() const {
    const std::scoped_lock lk(mu_);
    return chat_bodies_;
  }

 private:
  void ServeLoop() {
    while (running_.load(std::memory_order_acquire)) {
      pollfd pfd{};
      pfd.fd = listen_fd_;
      pfd.events = POLLIN;
      const int ready = ::poll(&pfd, 1, 25);
      if (ready <= 0 || (pfd.revents & POLLIN) == 0) {
        continue;
      }
      const int cfd = ::accept(listen_fd_, nullptr, nullptr);
      if (cfd < 0) {
        continue;
      }
#ifdef SO_NOSIGPIPE
      int nosig = 1;
      (void)::setsockopt(cfd, SOL_SOCKET, SO_NOSIGPIPE, &nosig, sizeof(nosig));
#endif
      timeval tv{};
      tv.tv_sec = 2;
      (void)::setsockopt(cfd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

      std::string req;
      std::array<char, 4096> buf{};
      size_t header_end = std::string::npos;
      size_t cl = 0;
      while (true) {
        const ssize_t n = ::recv(cfd, buf.data(), buf.size(), 0);
        if (n <= 0) {
          break;
        }
        req.append(buf.data(), static_cast<size_t>(n));
        if (header_end == std::string::npos) {
          header_end = req.find("\r\n\r\n");
          if (header_end != std::string::npos) {
            const size_t pos = req.find("Content-Length:");
            if (pos != std::string::npos && pos < header_end) {
              cl = static_cast<size_t>(std::strtoull(req.c_str() + pos + 15u, nullptr, 10));
            }
          }
        }
        if (header_end != std::string::npos && req.size() >= header_end + 4u + cl) {
          break;
        }
      }

      auto send_json = [&](std::string_view status, std::string_view body) {
        const std::string resp =
            "HTTP/1.1 " + std::string(status) +
            "\r\nContent-Type: application/json\r\nContent-Length: " + std::to_string(body.size()) +
            "\r\nConnection: close\r\n\r\n" + std::string(body);
        (void)::send(cfd, resp.data(), resp.size(), kSendFlags);
      };

      if (req.find("GET /api/tags") != std::string::npos) {
        send_json(
            "200 OK",
            R"({"models":[{"name":"qwen2.5-coder:7b","size":4700000000,"details":{"parameter_size":"7.6B","quantization_level":"Q4_K_M","family":"qwen2"}},{"name":"gemma3:12b","size":8100000000,"details":{"parameter_size":"12.2B","quantization_level":"Q4_K_M","family":"gemma3"}},{"name":"qwen2.5vl:7b","size":6000000000,"details":{"parameter_size":"8.3B","quantization_level":"Q4_K_M","family":"qwen25vl"}}]})");
        ::close(cfd);
        continue;
      }

      if (req.find("GET /api/ps") != std::string::npos) {
        send_json("200 OK",
                  R"({"models":[{"name":"qwen2.5-coder:7b","model":"qwen2.5-coder:7b"}]})");
        ::close(cfd);
        continue;
      }

      if (req.find("POST /api/show") != std::string::npos) {
        send_json("200 OK", R"({"model_info":{"qwen2.context_length":32768}})");
        ::close(cfd);
        continue;
      }

      const std::string body = (header_end != std::string::npos) ? req.substr(header_end + 4u) : "";
      Config cfg;
      bool emit_tool = false;
      {
        const std::scoped_lock lk(mu_);
        chat_bodies_.push_back(body);
        cfg = cfg_;
        if (!cfg_.first_round_tool_call_name.empty() && !tool_emitted_ &&
            body.find("\"tool_name\":\"" + cfg_.first_round_tool_call_name + "\"") ==
                std::string::npos) {
          emit_tool = true;
          tool_emitted_ = true;
        }
      }

      if (cfg.reject_tools_400 && body.find("\"tools\"") != std::string::npos) {
        send_json("400 Bad Request", R"({"error":"model does not support tools"})");
        ::close(cfd);
        continue;
      }

      if (emit_tool) {
        const std::string ndjson =
            std::string(
                R"({"message":{"role":"assistant","content":"","tool_calls":[{"id":"call_1","type":"function","function":{"name":")") +
            cfg.first_round_tool_call_name + R"(","arguments":)" + cfg.first_round_tool_call_args +
            R"(}}]},"done":true,"prompt_eval_count":)" + std::to_string(cfg.prompt_eval_count) +
            R"(,"prompt_eval_duration":)" + std::to_string(cfg.prompt_eval_duration) +
            R"(,"eval_count":16,"eval_duration":40000000})" + "\n";
        send_json("200 OK", ndjson);
        ::close(cfd);
        continue;
      }

      const std::string c1 = R"({"message":{"role":"assistant","content":")" + cfg.reply_text +
                             R"("},"done":false})" + "\n";
      const std::string c2 = R"({"message":{"role":"assistant","content":""},"done":true,)"
                             R"("prompt_eval_count":)" +
                             std::to_string(cfg.prompt_eval_count) + R"(,"prompt_eval_duration":)" +
                             std::to_string(cfg.prompt_eval_duration) + R"(,"eval_count":)" +
                             std::to_string(cfg.eval_count) + R"(,"eval_duration":)" +
                             std::to_string(cfg.eval_duration) + "}\n";
      send_json("200 OK", c1 + c2);
      ::close(cfd);
    }
  }

  mutable std::mutex mu_;
  Config cfg_;
  bool tool_emitted_ = false;
  std::vector<std::string> chat_bodies_;
  int listen_fd_ = -1;
  uint16_t port_ = 0;
  std::atomic<bool> running_{false};
  std::thread thread_;
};

TEST(SvppStudioCopilotTest, StandalonePatchNeverCertifiesOriginalTest) {
  svpp::studio::StudioController ctrl(std::nullopt, 0);
  ASSERT_TRUE(ctrl.LoadDemo("x-origin").has_value());
  const auto before = ctrl.DispatchRpc("get_workspace_summary", "{}");
  ASSERT_TRUE(before.has_value());
  struct Case {
    const char* source;
    const char* verdict;
    const char* reason;
  };
  // Using the same virtual filename (or even the same module name) does not establish
  // that the original test or failing assertion executed.
  constexpr Case cases[] = {
      {"module other; initial $finish; endmodule", "UNVERIFIED", "no_checks"},
      {"module x_origin_pipe; initial #1 $finish; endmodule", "UNVERIFIED", "no_checks"},
      {"module other; initial begin assert (1); #1 $finish; end endmodule", "UNVERIFIED",
       "snippet_only"},
      {"module other; initial begin assert (1); #10 $finish; end endmodule", "UNVERIFIED",
       "time_limit"},
      {"module other; initial begin assert (0); #10 $finish; end endmodule", "FAIL",
       "check_failed"},
      {R"(module other; initial $error(\"bad\"); endmodule)", "FAIL", "check_failed"},
      {R"(module other; initial $fatal(1, \"bad\"); endmodule)", "FAIL", "check_failed"},
      {"module broken(;; endmodule", "FAIL", "compile_error"},
  };
  for (const auto& c : cases) {
    SCOPED_TRACE(c.source);
    const auto res =
        ctrl.DispatchRpc("verify_rtl_patch",
                         std::string(R"({"path":"demo/x_origin_pipe.sv","maxTime":5,"source":")") +
                             c.source + R"("})");
    ASSERT_TRUE(res.has_value()) << res.error().Format();
    auto* doc = yyjson_read(res->data(), res->size(), 0);
    ASSERT_NE(doc, nullptr);
    auto* receipt = yyjson_doc_get_root(doc);
    EXPECT_STREQ(yyjson_get_str(yyjson_obj_get(receipt, "schema")), "svpp.verify_patch/2");
    EXPECT_STREQ(yyjson_get_str(yyjson_obj_get(receipt, "scope")), "snippet");
    EXPECT_TRUE(yyjson_is_false(yyjson_obj_get(receipt, "verified")));
    EXPECT_STREQ(yyjson_get_str(yyjson_obj_get(receipt, "verdict")), c.verdict);
    EXPECT_STREQ(yyjson_get_str(yyjson_obj_get(receipt, "reason")), c.reason);
    EXPECT_EQ(yyjson_obj_get(receipt, "x_eliminated"), nullptr);
    EXPECT_EQ(yyjson_obj_get(receipt, "diff_count"), nullptr);
    EXPECT_EQ(res->find("PASS"), std::string::npos);
    yyjson_doc_free(doc);
  }
  const auto after = ctrl.DispatchRpc("get_workspace_summary", "{}");
  ASSERT_TRUE(after.has_value());
  EXPECT_EQ(*before, *after);
}

TEST(SvppStudioCopilotTest, SnippetRejectsSimulatorFileAccess) {
  svpp::studio::StudioController ctrl(std::nullopt, 0);
  auto path = (std::filesystem::temp_directory_path() / "svpp-snippet-XXXXXX").string();
  const int fd = ::mkstemp(path.data());
  ASSERT_GE(fd, 0);
  EXPECT_EQ(::write(fd, "1\n", 2), 2);
  const std::string quoted = "\"" + path + "\"";
  const std::string operations[] = {
      "fd = $fopen(" + quoted + ", \"r\");",
      "$readmemh(" + quoted + ", mem);",
      "$readmemb(" + quoted + ", mem);",
      "fd = $fopen(" + quoted + ", \"w\");",
  };
  for (const auto& op : operations) {
    SCOPED_TRACE(op);
    const auto result = ctrl.VerifyRtlPatchJson(
        "snippet.sv", "module tb; logic [7:0] mem [0:1]; initial begin int fd; " + op +
                          " $finish; end endmodule");
    EXPECT_TRUE(result.has_value()) << result.error().Format();
    if (!result) {
      continue;
    }
    auto* doc = yyjson_read(result->data(), result->size(), 0);
    EXPECT_NE(doc, nullptr);
    if (doc != nullptr) {
      auto* receipt = yyjson_doc_get_root(doc);
      EXPECT_STREQ(yyjson_get_str(yyjson_obj_get(receipt, "verdict")), "FAIL");
      EXPECT_STREQ(yyjson_get_str(yyjson_obj_get(receipt, "reason")), "runtime_error");
      EXPECT_TRUE(yyjson_is_false(yyjson_obj_get(receipt, "verified")));
      EXPECT_NE(result->find("file I/O disabled"), std::string::npos) << *result;
      yyjson_doc_free(doc);
    }
  }
  char contents[4]{};
  EXPECT_EQ(::pread(fd, contents, sizeof(contents) - 1, 0), 2);
  EXPECT_STREQ(contents, "1\n");
  EXPECT_EQ(::close(fd), 0);
  EXPECT_EQ(::unlink(path.c_str()), 0);
}

TEST(SvppStudioCopilotTest, MultiTurnKvCachePrefixAndKeepAlivePreserved) {
  MockChatOllamaServer mock(MockChatOllamaServer::Config{
      .reply_text = "x_origin_pipe has 6 signals.",
      .prompt_eval_count = 64,
      .prompt_eval_duration = 35'000'000,
  });
  ASSERT_TRUE(mock.Start());

  svpp::studio::StudioController ctrl(std::nullopt, 0);
  ctrl.SetOllamaEndpoint(
      svpp::ai::OllamaEndpoint{.host = "127.0.0.1", .port = mock.Port(), .timeout_ms = 3000});

  // Turn 1 at initial cursor C1=62.
  auto t1 = ctrl.DispatchRpc("ask_ollama", R"({"question":"List the signals in this design"})");
  ASSERT_TRUE(t1.has_value());

  // Move cursor C1 to 15 before Turn 2.
  auto mv = ctrl.ApplyUiCommandJson(
      R"({"action":"focus_time","t_start":0,"t_end":62,"cursor_primary":15})");
  ASSERT_TRUE(mv.has_value());

  // Turn 2 at C1=15.
  auto t2 = ctrl.DispatchRpc("ask_ollama", R"({"question":"Check stage1_q now"})");
  ASSERT_TRUE(t2.has_value());

  const auto bodies = mock.RecordedChatBodies();
  ASSERT_EQ(bodies.size(), 2u);

  yyjson_doc* d1 = yyjson_read(bodies[0].data(), bodies[0].size(), 0);
  yyjson_doc* d2 = yyjson_read(bodies[1].data(), bodies[1].size(), 0);
  ASSERT_NE(d1, nullptr);
  ASSERT_NE(d2, nullptr);

  yyjson_val* r1 = yyjson_doc_get_root(d1);
  yyjson_val* r2 = yyjson_doc_get_root(d2);

  // 1. Default keep_alive is "60m".
  EXPECT_STREQ(yyjson_get_str(yyjson_obj_get(r1, "keep_alive")), "60m");
  EXPECT_STREQ(yyjson_get_str(yyjson_obj_get(r2, "keep_alive")), "60m");

  // 2. Static system prompt (`messages[0]`) is byte-for-byte IDENTICAL across turns
  //    and contains ZERO dynamic cursor times!
  yyjson_val* m1 = yyjson_obj_get(r1, "messages");
  yyjson_val* m2 = yyjson_obj_get(r2, "messages");
  ASSERT_TRUE(yyjson_is_arr(m1) && yyjson_is_arr(m2));
  const std::string sys1 = WriteJsonVal(yyjson_arr_get(m1, 0));
  const std::string sys2 = WriteJsonVal(yyjson_arr_get(m2, 0));
  EXPECT_EQ(sys1, sys2);
  EXPECT_EQ(sys1.find("C1=62"), std::string::npos);
  EXPECT_EQ(sys1.find("C1=15"), std::string::npos);

  // 3. Append-only history: Turn 2 preserves Turn 1 user & assistant verbatim and appends Turn 2
  //    with dynamic `C1=15` strictly inside the trailing user message!
  EXPECT_EQ(yyjson_arr_size(m1), 2u);
  EXPECT_EQ(yyjson_arr_size(m2), 4u);
  EXPECT_EQ(WriteJsonVal(yyjson_arr_get(m1, 1)), WriteJsonVal(yyjson_arr_get(m2, 1)));
  const std::string user2 = WriteJsonVal(yyjson_arr_get(m2, 3));
  EXPECT_NE(user2.find("C1=15"), std::string::npos);

  // 4. Fixed-order 10 tools JSON schema (incl. `wave_diagram`) is byte-for-byte IDENTICAL across
  // turns!
  yyjson_val* tools1 = yyjson_obj_get(r1, "tools");
  yyjson_val* tools2 = yyjson_obj_get(r2, "tools");
  ASSERT_TRUE(yyjson_is_arr(tools1) && yyjson_is_arr(tools2));
  EXPECT_EQ(yyjson_arr_size(tools1), 10u);
  const std::string tools1_json = WriteJsonVal(tools1);
  EXPECT_NE(tools1_json.find("\"wave_diagram\""), std::string::npos);
  EXPECT_EQ(tools1_json, WriteJsonVal(tools2));

  yyjson_doc_free(d1);
  yyjson_doc_free(d2);

  // 5. Verify `/compact` preserves `messages[0]` verbatim while collapsing prior turns.
  auto cmp = ctrl.DispatchRpc("compact_thread", "{}");
  ASSERT_TRUE(cmp.has_value());
  EXPECT_NE(cmp->find("\"compaction_count\":1"), std::string::npos);

  auto t3 = ctrl.DispatchRpc("ask_ollama", R"({"question":"Continue after compact"})");
  ASSERT_TRUE(t3.has_value());
  const auto bodies_after = mock.RecordedChatBodies();
  ASSERT_GE(bodies_after.size(), 4u);
  yyjson_doc* d3 = yyjson_read(bodies_after.back().data(), bodies_after.back().size(), 0);
  ASSERT_NE(d3, nullptr);
  yyjson_val* m3 = yyjson_obj_get(yyjson_doc_get_root(d3), "messages");
  ASSERT_TRUE(yyjson_is_arr(m3));
  EXPECT_EQ(WriteJsonVal(yyjson_arr_get(m3, 0)), sys1);
  EXPECT_NE(WriteJsonVal(yyjson_arr_get(m3, 1)).find("Compacted Conversation Summary #1"),
            std::string::npos);
  yyjson_doc_free(d3);

  mock.Stop();
}

TEST(SvppStudioCopilotTest, ToolCallLoopSseEventsAndAskModeHitlGating) {
  MockChatOllamaServer mock(MockChatOllamaServer::Config{
      .first_round_tool_call_name = "find_x_origin",
      .first_round_tool_call_args = R"({"signal":"x_origin_pipe.data_out","time":50})",
      .reply_text = "Root cause: stage1_q omitted from reset at demo/x_origin_pipe.sv:39.",
  });
  ASSERT_TRUE(mock.Start());

  svpp::studio::StudioController ctrl(std::nullopt, 0);
  ctrl.SetOllamaEndpoint(
      svpp::ai::OllamaEndpoint{.host = "127.0.0.1", .port = mock.Port(), .timeout_ms = 3000});
  svpp::studio::DriverServer server(ctrl, SVPP_STUDIO_DIST_DIR, 0);
  ASSERT_TRUE(server.Start().has_value());

  // Connect live SSE client to `/ui/events`.
  const int sse_fd = ::socket(AF_INET, SOCK_STREAM, 0);
  ASSERT_GE(sse_fd, 0);
  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_port = htons(server.Port());
  addr.sin_addr.s_addr = ::inet_addr("127.0.0.1");
  ASSERT_EQ(::connect(sse_fd, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)), 0);
  const std::string tok = server.AuthToken();
  const std::string sse_req = "GET /ui/events?token=" + tok +
                              " HTTP/1.1\r\nHost: 127.0.0.1\r\nAccept: text/event-stream\r\n\r\n";
  ASSERT_GT(::send(sse_fd, sse_req.data(), sse_req.size(), kSendFlags), 0);

  std::string sse;
  ASSERT_TRUE(ReadSseUntil(sse_fd, sse, "event: ollama_status", 1500));

  // Trigger async job -> expect copilot_tool_start -> copilot_tool_done -> copilot_token ->
  // copilot_done over SSE!
  const std::string start = HttpRequest(
      server.Port(), "POST", "/api/rpc",
      R"({"method":"start_ollama_job","args":{"mode":"ask","question":"Why is data_out X?"}})",
      tok);
  EXPECT_NE(start.find("200 OK"), std::string::npos);

  ASSERT_TRUE(ReadSseUntil(sse_fd, sse, "event: copilot_tool_start", 2500)) << sse;
  ASSERT_TRUE(ReadSseUntil(sse_fd, sse, "event: copilot_tool_done", 2500)) << sse;
  ASSERT_TRUE(ReadSseUntil(sse_fd, sse, "event: copilot_token", 2500)) << sse;
  ASSERT_TRUE(ReadSseUntil(sse_fd, sse, "event: copilot_done", 2500)) << sse;
  EXPECT_NE(sse.find("find_x_origin"), std::string::npos);
  EXPECT_NE(sse.find("x_origin_pipe.stage1_q"), std::string::npos);

  // Verify the second `/api/chat` round received the `role:"tool"` message!
  const auto bodies = mock.RecordedChatBodies();
  ASSERT_GE(bodies.size(), 2u);
  EXPECT_NE(bodies[1].find("\"role\":\"tool\""), std::string::npos);
  EXPECT_NE(bodies[1].find("\"tool_name\":\"find_x_origin\""), std::string::npos);

  // Verify Ask mode gates `control_sim` with an inline HITL UiDecision proposal instead of mutating
  // simulation directly.
  mock.SetConfig(MockChatOllamaServer::Config{
      .first_round_tool_call_name = "control_sim",
      .first_round_tool_call_args = R"({"action":"run_for","amount":25})",
      .reply_text = "Proposed simulation advance for approval.",
  });
  auto set_ask = ctrl.DispatchRpc("set_copilot_settings", R"({"mode":"ask"})");
  ASSERT_TRUE(set_ask.has_value());
  auto ask_res = ctrl.DispatchRpc("ask_ollama", R"({"question":"Run simulation 25 more ticks"})");
  ASSERT_TRUE(ask_res.has_value());
  const std::string ui_json = ctrl.GetUiStateJson();
  EXPECT_NE(ui_json.find("Approve simulation control: run_for"), std::string::npos);

  ::close(sse_fd);
  server.Stop();
  mock.Stop();
}

TEST(SvppStudioCopilotTest, ToolsRejected400GracefulFallbackAndModelSelectionMatch) {
  MockChatOllamaServer mock(MockChatOllamaServer::Config{
      .reject_tools_400 = true,
      .reply_text = "Fallback chat reply without tools.",
  });
  ASSERT_TRUE(mock.Start());

  svpp::studio::StudioController ctrl(std::nullopt, 0);
  ctrl.SetOllamaEndpoint(
      svpp::ai::OllamaEndpoint{.host = "127.0.0.1", .port = mock.Port(), .timeout_ms = 3000});

  // 1. Live `/api/tags` + `/api/ps` discovery returns VRAM status and capability hints.
  auto models_res = ctrl.DispatchRpc("list_ollama_models", R"({"refresh":true})");
  ASSERT_TRUE(models_res.has_value());
  EXPECT_NE(models_res->find("\"loaded_in_vram\":true"), std::string::npos);
  EXPECT_NE(models_res->find("\"vision_only_warning\":true"), std::string::npos);

  // 2. Selecting `gemma3:12b` updates `active_model` AND sends exact `"model":"gemma3:12b"` to
  //    `/api/chat` (fixing pill-vs-response mismatch!).
  auto sel_res = ctrl.DispatchRpc("set_ollama_model", R"({"model":"gemma3:12b"})");
  ASSERT_TRUE(sel_res.has_value());
  EXPECT_NE(sel_res->find("\"active_model\":\"gemma3:12b\""), std::string::npos);

  // 3. Mock returns HTTP 400 when `tools` is present -> must retry cleanly without `tools`!
  auto ask_res =
      ctrl.DispatchRpc("ask_ollama", R"({"question":"Explain non-blocking assignments"})");
  ASSERT_TRUE(ask_res.has_value());
  EXPECT_NE(ask_res->find("\"tools_fallback_used\":true"), std::string::npos);
  EXPECT_NE(ask_res->find("\"model\":\"gemma3:12b\""), std::string::npos);
  EXPECT_NE(ask_res->find("Fallback chat reply without tools."), std::string::npos);

  const auto bodies = mock.RecordedChatBodies();
  ASSERT_EQ(bodies.size(), 2u);
  EXPECT_NE(bodies[0].find("\"tools\""), std::string::npos);
  EXPECT_EQ(bodies[1].find("\"tools\""), std::string::npos);
  EXPECT_NE(bodies[1].find("\"model\":\"gemma3:12b\""), std::string::npos);

  mock.Stop();
}

}  // namespace
