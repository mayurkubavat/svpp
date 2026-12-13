/// @file svpp_studio_reliability_test.cpp
/// @brief Concurrency, SSE `/ui/events`, intent-aware Ollama routing, streaming/cancellation,
///        and C++23 Host <-> React JSON contract tests for SV++ Studio.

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
#include <filesystem>
#include <fstream>
#include <mutex>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "driver_server.hpp"
#include "studio_controller.hpp"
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
  tv.tv_usec = 0;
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

std::string HttpBody(const std::string& resp) {
  const size_t sep = resp.find("\r\n\r\n");
  if (sep == std::string::npos) {
    return {};
  }
  return resp.substr(sep + 4u);
}

/// Configurable loopback mock Ollama HTTP server for deterministic concurrency/streaming/cancel
/// tests. Zero detached threads; always cleanly joined on destruction.
class MockOllamaServer {
 public:
  struct Config {
    uint32_t generate_delay_ms = 0;
    bool stream_chunks = false;
    bool stall_for_cancel = false;
    std::vector<std::string> chunks = {"Stage1 ", "omitted ", "reset."};
    std::string reply_text = "Mock Ollama reply";
  };

  explicit MockOllamaServer(Config cfg) : cfg_(std::move(cfg)) {}

  ~MockOllamaServer() { Stop(); }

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
    if (::bind(listen_fd_, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) != 0) {
      ::close(listen_fd_);
      listen_fd_ = -1;
      return false;
    }
    if (::listen(listen_fd_, 16) != 0) {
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
  }

  [[nodiscard]] uint16_t Port() const noexcept { return port_; }

  [[nodiscard]] std::string LastGenerateBody() const {
    const std::scoped_lock lk(mu_);
    return last_generate_body_;
  }

 private:
  void ServeLoop() {
    while (running_.load(std::memory_order_acquire)) {
      pollfd pfd{};
      pfd.fd = listen_fd_;
      pfd.events = POLLIN;
      const int ready = ::poll(&pfd, 1, 30);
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

      if (req.find("GET /api/tags") != std::string::npos) {
        const std::string body =
            R"({"models":[{"name":"gemma3:12b"},{"name":"qwen2.5-coder:7b"}]})";
        const std::string resp =
            "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\n"
            "Content-Length: " +
            std::to_string(body.size()) + "\r\nConnection: close\r\n\r\n" + body;
        (void)::send(cfd, resp.data(), resp.size(), kSendFlags);
        ::close(cfd);
        continue;
      }

      Config cfg;
      {
        const std::scoped_lock lk(mu_);
        if (header_end != std::string::npos) {
          last_generate_body_ = req.substr(header_end + 4u);
        }
        cfg = cfg_;
      }

      if (cfg.stall_for_cancel) {
        const std::string hdr =
            "HTTP/1.1 200 OK\r\nContent-Type: application/x-ndjson\r\nConnection: close\r\n\r\n";
        (void)::send(cfd, hdr.data(), hdr.size(), kSendFlags);
        const std::string first = "{\"response\":\"Starting... \",\"done\":false}\n";
        (void)::send(cfd, first.data(), first.size(), kSendFlags);
        // Sleep in small increments so server stops immediately if client closes or test ends.
        for (int i = 0; i < 60 && running_.load(std::memory_order_acquire); ++i) {
          pollfd cpfd{};
          cpfd.fd = cfd;
          cpfd.events = POLLIN;
          if (::poll(&cpfd, 1, 50) > 0 && ((cpfd.revents & (POLLHUP | POLLERR)) != 0)) {
            break;
          }
          if ((cpfd.revents & POLLIN) != 0) {
            char tmp = 0;
            if (::recv(cfd, &tmp, 1, MSG_PEEK | MSG_DONTWAIT) == 0) {
              break;
            }
          }
        }
        ::close(cfd);
        continue;
      }

      if (cfg.generate_delay_ms > 0u) {
        const auto end_at = Clock::now() + std::chrono::milliseconds(cfg.generate_delay_ms);
        while (Clock::now() < end_at && running_.load(std::memory_order_acquire)) {
          std::this_thread::sleep_for(std::chrono::milliseconds(15));
        }
      }

      if (cfg.stream_chunks) {
        const std::string hdr =
            "HTTP/1.1 200 OK\r\nContent-Type: application/x-ndjson\r\n"
            "Transfer-Encoding: chunked\r\nConnection: close\r\n\r\n";
        (void)::send(cfd, hdr.data(), hdr.size(), kSendFlags);
        for (size_t i = 0; i < cfg.chunks.size(); ++i) {
          const bool last = (i + 1u == cfg.chunks.size());
          const std::string line = "{\"response\":\"" + cfg.chunks[i] +
                                   "\",\"done\":" + (last ? "true" : "false") + "}\n";
          std::ostringstream ch;
          ch << std::hex << line.size() << "\r\n" << line << "\r\n";
          const std::string frame = ch.str();
          (void)::send(cfd, frame.data(), frame.size(), kSendFlags);
          std::this_thread::sleep_for(std::chrono::milliseconds(15));
        }
        const std::string end_chunk = "0\r\n\r\n";
        (void)::send(cfd, end_chunk.data(), end_chunk.size(), kSendFlags);
      } else {
        const std::string body = "{\"response\":\"" + cfg.reply_text + "\",\"done\":true}\n";
        const std::string resp =
            "HTTP/1.1 200 OK\r\nContent-Type: application/x-ndjson\r\n"
            "Content-Length: " +
            std::to_string(body.size()) + "\r\nConnection: close\r\n\r\n" + body;
        (void)::send(cfd, resp.data(), resp.size(), kSendFlags);
      }
      ::close(cfd);
    }
  }

  mutable std::mutex mu_;
  Config cfg_;
  std::string last_generate_body_;
  int listen_fd_ = -1;
  uint16_t port_ = 0;
  std::atomic<bool> running_{false};
  std::thread thread_;
};

/// Reads from an open SSE socket until `needle` appears or `timeout_ms` elapses.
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

TEST(SvppStudioReliabilityTest, IntentClassificationRoutesConversationalVsDebug) {
  svpp::ai::PromptContext ctx;
  ctx.known_signals = {"x_origin_pipe.clk", "x_origin_pipe.rst_n", "x_origin_pipe.stage1_q",
                       "x_origin_pipe.stage2_q", "x_origin_pipe.data_out"};
  ctx.has_active_x = true;

  const auto hi = svpp::ai::ClassifyPromptIntent("Hi", ctx);
  EXPECT_EQ(hi.intent, svpp::ai::PromptIntent::kConversational);
  EXPECT_FALSE(hi.attach_evidence);

  const auto about = svpp::ai::ClassifyPromptIntent("What is sv++?", ctx);
  EXPECT_EQ(about.intent, svpp::ai::PromptIntent::kConversational);
  EXPECT_FALSE(about.attach_evidence);

  const auto general_sv =
      svpp::ai::ClassifyPromptIntent("Explain always_ff vs always_comb in SystemVerilog", ctx);
  EXPECT_EQ(general_sv.intent, svpp::ai::PromptIntent::kGeneralSv);
  EXPECT_FALSE(general_sv.attach_evidence);

  const auto x_q = svpp::ai::ClassifyPromptIntent("Why is data_out X?", ctx);
  EXPECT_EQ(x_q.intent, svpp::ai::PromptIntent::kXOriginDebug);
  EXPECT_TRUE(x_q.attach_evidence);
  ASSERT_TRUE(x_q.mentioned_signal.has_value());
  EXPECT_EQ(*x_q.mentioned_signal, "x_origin_pipe.data_out");

  const auto cone_q = svpp::ai::ClassifyPromptIntent("What drives stage2_q?", ctx);
  EXPECT_EQ(cone_q.intent, svpp::ai::PromptIntent::kDriverConeDebug);
  EXPECT_TRUE(cone_q.attach_evidence);
  ASSERT_TRUE(cone_q.mentioned_signal.has_value());
  EXPECT_EQ(*cone_q.mentioned_signal, "x_origin_pipe.stage2_q");

  const auto diff_q = svpp::ai::ClassifyPromptIntent("Why did diff_traces diverge at t_div?", ctx);
  EXPECT_EQ(diff_q.intent, svpp::ai::PromptIntent::kDiffTriage);
  EXPECT_TRUE(diff_q.attach_evidence);

  ctx.explicit_evidence_requested = true;
  const auto forced = svpp::ai::ClassifyPromptIntent("Hi", ctx);
  EXPECT_TRUE(forced.attach_evidence);
}

TEST(SvppStudioReliabilityTest, ConcurrentUiStateResponsiveWhileOllamaSlow) {
  MockOllamaServer mock_ollama(MockOllamaServer::Config{
      .generate_delay_ms = 550,
      .stream_chunks = false,
      .reply_text = "Root cause: stage1_q omitted from reset.",
  });
  ASSERT_TRUE(mock_ollama.Start());

  svpp::studio::StudioController ctrl(std::nullopt, 0);
  ctrl.SetOllamaEndpoint(svpp::ai::OllamaEndpoint{
      .host = "127.0.0.1", .port = mock_ollama.Port(), .timeout_ms = 3000});
  svpp::studio::DriverServer server(ctrl, SVPP_STUDIO_DIST_DIR, 0);
  ASSERT_TRUE(server.Start().has_value());

  std::string ollama_resp;
  const std::string tok = server.AuthToken();
  std::thread slow_client([&]() {
    ollama_resp =
        HttpRequest(server.Port(), "POST", "/api/rpc",
                    R"({"method":"ask_ollama","args":{"question":"Why is data_out X?"}})", tok);
  });

  // Wait briefly so `ask_ollama` is actively blocked on mock Ollama HTTP I/O.
  std::this_thread::sleep_for(std::chrono::milliseconds(60));

  const auto t0 = Clock::now();
  for (int i = 0; i < 6; ++i) {
    const std::string st = HttpRequest(server.Port(), "GET", "/ui/state", "", tok);
    EXPECT_NE(st.find("200 OK"), std::string::npos);
    EXPECT_NE(st.find("svpp.ui_state/1"), std::string::npos);
  }
  const std::string cmd_resp =
      HttpRequest(server.Port(), "POST", "/ui/command",
                  R"({"action":"focus_time","t_start":0,"t_end":60,"cursor_primary":30})", tok);
  EXPECT_NE(cmd_resp.find("200 OK"), std::string::npos);
  EXPECT_NE(cmd_resp.find("\"cursor_primary\":30"), std::string::npos);

  const std::string wave_resp = HttpRequest(server.Port(), "POST", "/api/rpc",
                                            R"({"method":"get_waveform_window","args":{}})", tok);
  EXPECT_NE(wave_resp.find("200 OK"), std::string::npos);
  EXPECT_NE(wave_resp.find("x_origin_pipe.data_out"), std::string::npos);

  const auto ui_elapsed_ms =
      std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - t0).count();
  // All 8 UI requests must complete well before the 550ms Ollama HTTP delay finishes.
  EXPECT_LT(ui_elapsed_ms, 400);

  slow_client.join();
  EXPECT_NE(ollama_resp.find("200 OK"), std::string::npos);
  EXPECT_NE(ollama_resp.find("\"used_evidence\":true"), std::string::npos);
  EXPECT_NE(ollama_resp.find("stage1_q omitted from reset"), std::string::npos);

  server.Stop();
  mock_ollama.Stop();
}

TEST(SvppStudioReliabilityTest, SseEventsStreamingChunksAndCancellation) {
  MockOllamaServer mock_ollama(MockOllamaServer::Config{
      .generate_delay_ms = 0,
      .stream_chunks = true,
      .chunks = {"Stage1 ", "omitted ", "reset."},
  });
  ASSERT_TRUE(mock_ollama.Start());

  svpp::studio::StudioController ctrl(std::nullopt, 0);
  ctrl.SetOllamaEndpoint(svpp::ai::OllamaEndpoint{
      .host = "127.0.0.1", .port = mock_ollama.Port(), .timeout_ms = 3000});
  svpp::studio::DriverServer server(ctrl, SVPP_STUDIO_DIST_DIR, 0);
  ASSERT_TRUE(server.Start().has_value());

  // 1. Connect raw SSE client to `GET /ui/events`.
  const int sse_fd = ::socket(AF_INET, SOCK_STREAM, 0);
  ASSERT_GE(sse_fd, 0);
  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_port = htons(server.Port());
  addr.sin_addr.s_addr = ::inet_addr("127.0.0.1");
  ASSERT_EQ(::connect(sse_fd, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)), 0);
  const std::string tok = server.AuthToken();
  const std::string sse_req = "GET /ui/events?token=" + tok +
                              " HTTP/1.1\r\nHost: 127.0.0.1\r\nAccept: "
                              "text/event-stream\r\n\r\n";
  ASSERT_GT(::send(sse_fd, sse_req.data(), sse_req.size(), kSendFlags), 0);

  std::string sse_stream;
  ASSERT_TRUE(ReadSseUntil(sse_fd, sse_stream, "event: ollama_status", 1500)) << sse_stream;
  EXPECT_NE(sse_stream.find("200 OK"), std::string::npos);
  EXPECT_NE(sse_stream.find("text/event-stream"), std::string::npos);
  EXPECT_NE(sse_stream.find("event: ui_state"), std::string::npos);
  EXPECT_NE(sse_stream.find("svpp.ui_state/1"), std::string::npos);

  // 2. Mutate UI state and verify live SSE push.
  const std::string cmd_resp =
      HttpRequest(server.Port(), "POST", "/ui/command",
                  R"({"action":"focus_time","t_start":10,"t_end":50,"cursor_primary":35})", tok);
  EXPECT_NE(cmd_resp.find("200 OK"), std::string::npos);
  ASSERT_TRUE(ReadSseUntil(sse_fd, sse_stream, "\"cursor_primary\":35", 1500)) << sse_stream;

  // 3. Start async streaming Ollama job -> verify incremental `ollama_chunk` + `ollama_job`.
  const std::string start_resp = HttpRequest(
      server.Port(), "POST", "/api/rpc",
      R"({"method":"start_ollama_job","args":{"mode":"ask","question":"Why is data_out X?"}})",
      tok);
  EXPECT_NE(start_resp.find("200 OK"), std::string::npos);
  EXPECT_NE(start_resp.find("\"status\":\"running\""), std::string::npos);

  ASSERT_TRUE(ReadSseUntil(sse_fd, sse_stream, "event: ollama_chunk", 2000)) << sse_stream;
  ASSERT_TRUE(ReadSseUntil(sse_fd, sse_stream, "\"status\":\"completed\"", 2000)) << sse_stream;
  EXPECT_NE(sse_stream.find("Stage1 omitted reset."), std::string::npos);

  // 4. Switch mock Ollama to stall mode, start a job, cancel it, and verify fast cancellation!
  mock_ollama.SetConfig(MockOllamaServer::Config{
      .stall_for_cancel = true,
  });
  const auto cancel_t0 = Clock::now();
  const std::string start2 =
      HttpRequest(server.Port(), "POST", "/api/rpc",
                  R"({"method":"start_ollama_job","args":{"mode":"ask","question":"Hi"}})", tok);
  EXPECT_NE(start2.find("200 OK"), std::string::npos);
  ASSERT_TRUE(ReadSseUntil(sse_fd, sse_stream, "Starting...", 1500)) << sse_stream;

  const std::string cancel_resp = HttpRequest(server.Port(), "POST", "/api/rpc",
                                              R"({"method":"cancel_ollama_job","args":{}})", tok);
  EXPECT_NE(cancel_resp.find("200 OK"), std::string::npos);
  EXPECT_NE(cancel_resp.find("\"cancelled\":true"), std::string::npos);
  ASSERT_TRUE(ReadSseUntil(sse_fd, sse_stream, "\"status\":\"cancelled\"", 1500)) << sse_stream;

  const auto cancel_elapsed_ms =
      std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - cancel_t0).count();
  EXPECT_LT(cancel_elapsed_ms, 1500);

  ::close(sse_fd);
  server.Stop();
  mock_ollama.Stop();
}

TEST(SvppStudioReliabilityTest, HealthCheckAndConversationalPromptSkipsXOriginDump) {
  MockOllamaServer mock_ollama(MockOllamaServer::Config{
      .reply_text = "Hello! SV++ is a pure C++23 SystemVerilog and SystemC simulator.",
  });
  ASSERT_TRUE(mock_ollama.Start());

  svpp::studio::StudioController ctrl(std::nullopt, 0);
  ctrl.SetOllamaEndpoint(svpp::ai::OllamaEndpoint{
      .host = "127.0.0.1", .port = mock_ollama.Port(), .timeout_ms = 2000});
  svpp::studio::DriverServer server(ctrl, SVPP_STUDIO_DIST_DIR, 0);
  ASSERT_TRUE(server.Start().has_value());

  // 1. Health check against live mock `/api/tags`.
  const std::string tok = server.AuthToken();
  const std::string health_ok =
      HttpRequest(server.Port(), "POST", "/api/rpc",
                  R"({"method":"check_ollama_status","args":{"refresh":true}})", tok);
  EXPECT_NE(health_ok.find("200 OK"), std::string::npos);
  EXPECT_NE(health_ok.find("\"reachable\":true"), std::string::npos);
  EXPECT_NE(health_ok.find("gemma3:12b"), std::string::npos);
  EXPECT_NE(health_ok.find("qwen2.5-coder:7b"), std::string::npos);

  // 2. Greeting `"Hi"` must NOT run FindXOrigin or attach `svpp.evidence/1`!
  const std::string hi_resp =
      HttpRequest(server.Port(), "POST", "/api/rpc",
                  R"({"method":"ask_ollama","args":{"question":"Hi"}})", tok);
  EXPECT_NE(hi_resp.find("200 OK"), std::string::npos);
  EXPECT_NE(hi_resp.find("\"intent\":\"conversational\""), std::string::npos);
  EXPECT_NE(hi_resp.find("\"used_evidence\":false"), std::string::npos);
  EXPECT_NE(hi_resp.find("\"citations\":[]"), std::string::npos);
  EXPECT_NE(hi_resp.find("\"last_evidence\":null"), std::string::npos);
  EXPECT_EQ(mock_ollama.LastGenerateBody().find("svpp.evidence/1"), std::string::npos);

  // 3. Health check against closed port reports offline cleanly without hanging.
  ctrl.SetOllamaEndpoint(
      svpp::ai::OllamaEndpoint{.host = "127.0.0.1", .port = 1, .timeout_ms = 250});
  const std::string health_off =
      HttpRequest(server.Port(), "POST", "/api/rpc",
                  R"({"method":"check_ollama_status","args":{"refresh":true}})", tok);
  EXPECT_NE(health_off.find("200 OK"), std::string::npos);
  EXPECT_NE(health_off.find("\"reachable\":false"), std::string::npos);

  // 4. Static-file path traversal hardening (`//etc/passwd`, `/../CMakeLists.txt` -> 403).
  const std::string trav_abs = HttpRequest(server.Port(), "GET", "//etc/passwd");
  EXPECT_NE(trav_abs.find("403 Forbidden"), std::string::npos);
  const std::string trav_dot = HttpRequest(server.Port(), "GET", "/../CMakeLists.txt");
  EXPECT_NE(trav_dot.find("403 Forbidden"), std::string::npos);
  const std::string trav_bs = HttpRequest(server.Port(), "GET", R"(/\etc\passwd)");
  EXPECT_NE(trav_bs.find("403 Forbidden"), std::string::npos);

  server.Stop();
  mock_ollama.Stop();
}

void ExpectObjectKeysMatchFixture(const std::string& label, const std::string& actual_json,
                                  yyjson_val* fixture_obj) {
  ASSERT_TRUE(fixture_obj != nullptr && yyjson_is_obj(fixture_obj)) << label;
  yyjson_doc* adoc = yyjson_read(actual_json.data(), actual_json.size(), 0);
  ASSERT_NE(adoc, nullptr) << label << " produced invalid JSON: " << actual_json;
  yyjson_val* aroot = yyjson_doc_get_root(adoc);
  ASSERT_TRUE(yyjson_is_obj(aroot)) << label;

  yyjson_obj_iter iter = yyjson_obj_iter_with(fixture_obj);
  yyjson_val* key = nullptr;
  while ((key = yyjson_obj_iter_next(&iter)) != nullptr) {
    yyjson_val* fval = yyjson_obj_iter_get_val(key);
    const char* kstr = yyjson_get_str(key);
    yyjson_val* aval = yyjson_obj_get(aroot, kstr);
    EXPECT_NE(aval, nullptr) << label << " missing contract key '" << kstr << "'";
    if (aval != nullptr && !yyjson_is_null(fval) && !yyjson_is_null(aval)) {
      EXPECT_EQ(yyjson_get_type(aval), yyjson_get_type(fval))
          << label << " type mismatch on key '" << kstr << "'";
    }
  }
  yyjson_doc_free(adoc);
}

TEST(SvppStudioReliabilityTest, HostJsonContractMatchesFrontendFixtureSchema) {
  std::ifstream in(SVPP_STUDIO_CONTRACT_FIXTURE_PATH);
  ASSERT_TRUE(in.is_open()) << "Missing contract fixture: " << SVPP_STUDIO_CONTRACT_FIXTURE_PATH;
  std::ostringstream ss;
  ss << in.rdbuf();
  const std::string raw = ss.str();

  yyjson_doc* fdoc = yyjson_read(raw.data(), raw.size(), 0);
  ASSERT_NE(fdoc, nullptr);
  yyjson_val* froot = yyjson_doc_get_root(fdoc);

  svpp::studio::StudioController ctrl(std::nullopt, 0);
  ctrl.SetOllamaEndpoint(
      svpp::ai::OllamaEndpoint{.host = "127.0.0.1", .port = 1, .timeout_ms = 150});

  ExpectObjectKeysMatchFixture("ui_state", ctrl.GetUiStateJson(),
                               yyjson_obj_get(froot, "ui_state"));

  auto ws = ctrl.DispatchRpc("get_workspace_summary", "{}");
  ASSERT_TRUE(ws.has_value());
  ExpectObjectKeysMatchFixture("workspace_summary", *ws,
                               yyjson_obj_get(froot, "workspace_summary"));

  auto wave = ctrl.DispatchRpc("get_waveform_window", "{}");
  ASSERT_TRUE(wave.has_value());
  ExpectObjectKeysMatchFixture("waveform_window", *wave, yyjson_obj_get(froot, "waveform_window"));

  auto xorig =
      ctrl.DispatchRpc("run_find_x_origin", R"({"signal":"x_origin_pipe.data_out","time":50})");
  ASSERT_TRUE(xorig.has_value());
  ExpectObjectKeysMatchFixture("find_x_origin", *xorig, yyjson_obj_get(froot, "find_x_origin"));

  auto cone = ctrl.DispatchRpc("run_active_driver_cone",
                               R"({"signal":"x_origin_pipe.data_out","time":50})");
  ASSERT_TRUE(cone.has_value());
  ExpectObjectKeysMatchFixture("active_driver_cone", *cone,
                               yyjson_obj_get(froot, "active_driver_cone"));

  auto insp = ctrl.DispatchRpc("run_inspect_state", R"({"time":50,"query":"*"})");
  ASSERT_TRUE(insp.has_value());
  ExpectObjectKeysMatchFixture("inspect_state", *insp, yyjson_obj_get(froot, "inspect_state"));

  auto wwin = ctrl.DispatchRpc("run_wave_window", R"({"tStart":0,"tEnd":50})");
  ASSERT_TRUE(wwin.has_value());
  ExpectObjectKeysMatchFixture("query_wave_window", *wwin,
                               yyjson_obj_get(froot, "query_wave_window"));

  const auto tmp_dir = std::filesystem::temp_directory_path() / "svpp_contract_diff_test";
  std::filesystem::create_directories(tmp_dir);
  const auto ref_sv = tmp_dir / "ref.sv";
  {
    std::ofstream out(ref_sv);
    out << "module x_origin_pipe;\n"
           "  logic clk, rst_n; logic [7:0] data_in, stage1_q, stage2_q, data_out;\n"
           "  initial begin clk = 0; rst_n = 0; data_in = 8'h01; end\n"
           "  always #5 clk = ~clk;\n"
           "  always @(posedge clk) begin\n"
           "    if (!rst_n) begin stage1_q <= 8'h00; stage2_q <= 8'h00; data_out <= 8'h00; end\n"
           "    else begin stage1_q <= stage1_q + data_in; stage2_q <= stage1_q; data_out <= "
           "stage2_q; end\n"
           "  end\n"
           "  initial begin #12; rst_n = 1; #50; $finish; end\n"
           "endmodule\n";
  }
  auto diff = ctrl.DispatchRpc("run_diff_traces",
                               std::string(R"({"refPath":")") + ref_sv.string() + R"("})");
  ASSERT_TRUE(diff.has_value());
  ExpectObjectKeysMatchFixture("diff_traces", *diff, yyjson_obj_get(froot, "diff_traces"));

  auto ask_conv = ctrl.DispatchRpc("ask_ollama", R"({"question":"Hi"})");
  ASSERT_TRUE(ask_conv.has_value());
  ExpectObjectKeysMatchFixture("ask_ollama_conversational", *ask_conv,
                               yyjson_obj_get(froot, "ask_ollama_conversational"));

  auto ask_dbg = ctrl.DispatchRpc("ask_ollama", R"({"question":"Why is data_out X?"})");
  ASSERT_TRUE(ask_dbg.has_value());
  ExpectObjectKeysMatchFixture("ask_ollama_debug", *ask_dbg,
                               yyjson_obj_get(froot, "ask_ollama_debug"));

  auto status = ctrl.DispatchRpc("check_ollama_status", R"({"refresh":false})");
  ASSERT_TRUE(status.has_value());
  ExpectObjectKeysMatchFixture("ollama_status", *status, yyjson_obj_get(froot, "ollama_status"));

  auto job = ctrl.DispatchRpc("get_ollama_job", "{}");
  ASSERT_TRUE(job.has_value());
  ExpectObjectKeysMatchFixture("ollama_job", *job, yyjson_obj_get(froot, "ollama_job"));

  // Suppress unused helper warning if HttpBody is only used in future tests.
  EXPECT_TRUE(HttpBody("HTTP/1.1 200 OK\r\n\r\n{}") == "{}");

  std::filesystem::remove_all(tmp_dir);
  yyjson_doc_free(fdoc);
}

TEST(SvppStudioReliabilityTest, WaveformWindowHonorsZoomedViewportEndTime) {
  // Regression guard: `get_waveform_window` without explicit tStart/tEnd MUST return
  // the active zoomed viewport `[t_start, t_end]` rather than clamping `t_end` back up
  // to `last_run_.end_time` (which previously snapped zoomed views back to full trace).
  svpp::studio::StudioController ctrl(std::nullopt, 0);
  ctrl.SetOllamaEndpoint(
      svpp::ai::OllamaEndpoint{.host = "127.0.0.1", .port = 1, .timeout_ms = 150});

  const auto focused = ctrl.DispatchRpc(
      "apply_ui_command",
      R"({"command":{"action":"focus_time","t_start":20,"t_end":40,"cursor_primary":0,"cursor_secondary":null}})");
  ASSERT_TRUE(focused.has_value()) << focused.error().message;

  const auto wave = ctrl.DispatchRpc("get_waveform_window", "{}");
  ASSERT_TRUE(wave.has_value()) << wave.error().message;

  yyjson_doc* doc = yyjson_read(wave->data(), wave->size(), 0);
  ASSERT_NE(doc, nullptr);
  yyjson_val* root = yyjson_doc_get_root(doc);
  ASSERT_NE(root, nullptr);

  const uint64_t ts = yyjson_get_uint(yyjson_obj_get(root, "t_start"));
  const uint64_t te = yyjson_get_uint(yyjson_obj_get(root, "t_end"));
  const uint64_t end_time = yyjson_get_uint(yyjson_obj_get(root, "end_time"));
  EXPECT_EQ(ts, 20u);
  EXPECT_EQ(te, 40u);
  EXPECT_GT(end_time, te);
  yyjson_doc_free(doc);
}

TEST(SvppStudioReliabilityTest, WaveDiagramRpcAndMailboxPatchRoundtrip) {
  const auto mb_dir = std::filesystem::temp_directory_path() / "svpp_wave_diagram_mb_test";
  std::filesystem::remove_all(mb_dir);
  std::filesystem::create_directories(mb_dir / "inbox");

  svpp::studio::StudioController ctrl(mb_dir, 0);
  ctrl.SetOllamaEndpoint(
      svpp::ai::OllamaEndpoint{.host = "127.0.0.1", .port = 1, .timeout_ms = 150});

  const auto r1 = ctrl.DispatchRpc(
      "apply_wave_diagram",
      R"({"op":"merge","refClock":{"signal":"x_origin_pipe.clk","edge":"posedge"},"relations":[{"id":"r1","fromSignal":"x_origin_pipe.rst_n","fromTime":12,"toSignal":"x_origin_pipe.stage1_q","toTime":25,"style":"spline","label":"reset"}]})");
  ASSERT_TRUE(r1.has_value()) << r1.error().message;
  EXPECT_NE(r1->find("\"r1\""), std::string::npos);

  const auto g1 = ctrl.DispatchRpc("get_wave_diagram", "{}");
  ASSERT_TRUE(g1.has_value());
  EXPECT_NE(g1->find("x_origin_pipe.clk"), std::string::npos);

  // Verify atomic POSIX mailbox (`sv++ mcp` -> `SV++.app`) delivers `wave_diagram` patch live.
  {
    std::ofstream out(mb_dir / "inbox" / "wave_diagram_1.json");
    out << R"({"action":"wave_diagram","patch":{"op":"merge","timeFolds":[{"id":"f1","tStart":30,"tEnd":45,"label":"idle"}]}})";
  }
  ctrl.PollMailboxOnce();
  const auto g2 = ctrl.DispatchRpc("get_wave_diagram", "{}");
  ASSERT_TRUE(g2.has_value());
  EXPECT_NE(g2->find("\"f1\""), std::string::npos);

  std::filesystem::remove_all(mb_dir);
}

}  // namespace
