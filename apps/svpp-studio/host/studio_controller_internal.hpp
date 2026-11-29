// =============================================================================
// studio_controller_internal.hpp — Shared Private Helpers for StudioController TUs
// =============================================================================

#pragma once

#include <yyjson.h>

#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <optional>
#include <string>
#include <string_view>

#include "studio_controller.hpp"

namespace svpp::studio::detail {

inline constexpr std::string_view kDemoXOriginSv = R"sv(
module x_origin_pipe;
  logic clk;
  logic rst_n;
  logic [7:0] data_in;
  logic [7:0] stage1_q;
  logic [7:0] stage2_q;
  logic [7:0] data_out;

  initial begin
    clk = 0;
    rst_n = 0;
    data_in = 8'h01;
  end

  always #5 clk = ~clk;

  always @(posedge clk) begin
    if (!rst_n) begin
      // Intentional bug: stage1_q omitted from reset!
      stage2_q <= 8'h00;
      data_out <= 8'h00;
    end else begin
      stage1_q <= stage1_q + data_in;
      stage2_q <= stage1_q;
      data_out <= stage2_q;
    end
  end

  initial begin
    #12; rst_n = 1;
    #50; $finish;
  end
endmodule
)sv";

inline constexpr std::string_view kDemoCounterSv = R"sv(
module counter_top;
  logic clk;
  logic rst_n;
  logic [7:0] count;

  initial begin clk = 0; rst_n = 0; end
  always #5 clk = ~clk;

  always @(posedge clk) begin
    if (!rst_n) count <= 8'h00;
    else count <= count + 8'h01;
  end

  initial begin
    #12; rst_n = 1;
    #80; $finish;
  end
endmodule
)sv";

inline constexpr std::string_view kDemoTristateSv = R"sv(
module tristate_top;
  logic oe_a, oe_b;
  logic [7:0] drv_a, drv_b;
  tri [7:0] bus;

  assign bus = oe_a ? drv_a : 8'hzz;
  assign bus = oe_b ? drv_b : 8'hzz;

  initial begin
    oe_a = 0; oe_b = 0; drv_a = 8'ha5; drv_b = 8'h5a; #10;
    oe_a = 1; #10;
    oe_a = 0; #10;
    oe_b = 1; #10;
    oe_a = 1; #10;
    $finish;
  end
endmodule
)sv";

inline std::string WriteMut(yyjson_mut_doc* doc) {
  size_t len = 0;
  char* raw = yyjson_mut_write(doc, YYJSON_WRITE_NOFLAG, &len);
  std::string out(raw != nullptr ? raw : "{}", raw != nullptr ? len : 2);
  std::free(raw);
  yyjson_mut_doc_free(doc);
  return out;
}

inline std::optional<std::string> OptStr(yyjson_val* obj, const char* key) {
  if (obj == nullptr || !yyjson_is_obj(obj)) {
    return std::nullopt;
  }
  yyjson_val* v = yyjson_obj_get(obj, key);
  if (v != nullptr && yyjson_is_str(v)) {
    return std::string(yyjson_get_str(v), yyjson_get_len(v));
  }
  return std::nullopt;
}

inline std::optional<uint64_t> OptU64(yyjson_val* obj, const char* key) {
  if (obj == nullptr || !yyjson_is_obj(obj)) {
    return std::nullopt;
  }
  yyjson_val* v = yyjson_obj_get(obj, key);
  if (v != nullptr && yyjson_is_uint(v)) {
    return yyjson_get_uint(v);
  }
  if (v != nullptr && yyjson_is_sint(v) && yyjson_get_sint(v) >= 0) {
    return static_cast<uint64_t>(yyjson_get_sint(v));
  }
  return std::nullopt;
}

inline std::optional<bool> OptBool(yyjson_val* obj, const char* key) {
  if (obj == nullptr || !yyjson_is_obj(obj)) {
    return std::nullopt;
  }
  yyjson_val* v = yyjson_obj_get(obj, key);
  if (v != nullptr && yyjson_is_bool(v)) {
    return yyjson_get_bool(v);
  }
  return std::nullopt;
}

inline uint64_t NowEpochMs() {
  return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                   std::chrono::system_clock::now().time_since_epoch())
                                   .count());
}

[[nodiscard]] std::vector<std::string> ExtractCitations(const wavedb::EvidencePacket& pkt);
[[nodiscard]] std::vector<std::string> ParseStringArray(yyjson_val* args, const char* key);
[[nodiscard]] std::string TruncateTitle(std::string_view q);

[[nodiscard]] yyjson_mut_val* BuildOllamaStatusObj(yyjson_mut_doc* doc,
                                                   const CachedOllamaStatus& status);
[[nodiscard]] std::string SerializeOllamaStatusJson(const CachedOllamaStatus& status);

[[nodiscard]] yyjson_mut_val* BuildChatMetricsObj(yyjson_mut_doc* doc,
                                                  const ai::ChatMetrics& metrics);
[[nodiscard]] yyjson_mut_val* BuildOllamaJobObj(yyjson_mut_doc* doc, const OllamaJobSnapshot& job);
[[nodiscard]] std::string SerializeOllamaJobJson(const OllamaJobSnapshot& job);
[[nodiscard]] std::string SerializeCopilotSettingsJson(const CopilotSettings& settings);
[[nodiscard]] std::string SerializeThreadListJson(const std::vector<ai::ChatThread>& threads,
                                                  std::string_view active_thread_id);
[[nodiscard]] std::string SerializeThreadDetailJson(const ai::ChatThread& thread);
[[nodiscard]] std::string SerializeTokenEventJson(std::string_view job_id,
                                                  std::string_view thread_id,
                                                  std::string_view delta, size_t accumulated_len);
[[nodiscard]] std::string SerializeToolStartJson(std::string_view job_id,
                                                 std::string_view thread_id,
                                                 const ai::ToolCallEvent& ev);
[[nodiscard]] std::string SerializeToolDoneJson(std::string_view job_id, std::string_view thread_id,
                                                const ai::ToolDoneEvent& ev);
[[nodiscard]] std::string SerializeCopilotErrorJson(std::string_view job_id,
                                                    std::string_view thread_id,
                                                    std::string_view error);

[[nodiscard]] std::string BuildDiffTracesEvidenceJson(const wavedb::EvidencePacket& pkt,
                                                      size_t compared_ports);

}  // namespace svpp::studio::detail
