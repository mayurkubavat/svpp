/// @file svpp_dev_mcp_rung6_test.cpp
/// @brief Dedicated GoogleTest suite for Rung 6 AST reducer (`svdev_reduce_repro`) and
///        deterministic anonymizer / leak gate / GTest emission (`svdev_anonymize_sv`).

#include <gtest/gtest.h>
#include <yyjson.h>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <vector>

#include "svpp/dev_mcp/server.hpp"

namespace {

using svpp::dev_mcp::DevMcpServer;

struct JsonDoc {
  yyjson_doc* doc = nullptr;
  explicit JsonDoc(std::string_view text) { doc = yyjson_read(text.data(), text.size(), 0); }
  ~JsonDoc() {
    if (doc != nullptr) {
      yyjson_doc_free(doc);
    }
  }
  JsonDoc(const JsonDoc&) = delete;
  JsonDoc& operator=(const JsonDoc&) = delete;
  [[nodiscard]] yyjson_val* Root() const noexcept {
    return doc != nullptr ? yyjson_doc_get_root(doc) : nullptr;
  }
};

std::string GetStr(yyjson_val* obj, const char* key) {
  if (obj == nullptr) return {};
  yyjson_val* v = yyjson_obj_get(obj, key);
  return (v != nullptr && yyjson_is_str(v)) ? std::string(yyjson_get_str(v), yyjson_get_len(v))
                                            : std::string{};
}

bool GetBool(yyjson_val* obj, const char* key, bool def = false) {
  if (obj == nullptr) return def;
  yyjson_val* v = yyjson_obj_get(obj, key);
  return (v != nullptr && yyjson_is_bool(v)) ? yyjson_get_bool(v) : def;
}

uint64_t GetU64(yyjson_val* obj, const char* key, uint64_t def = 0) {
  if (obj == nullptr) return def;
  yyjson_val* v = yyjson_obj_get(obj, key);
  if (v == nullptr) return def;
  if (yyjson_is_uint(v)) return yyjson_get_uint(v);
  if (yyjson_is_sint(v) && yyjson_get_sint(v) >= 0) {
    return static_cast<uint64_t>(yyjson_get_sint(v));
  }
  return def;
}

std::string ToLower(std::string_view s) {
  std::string out(s);
  for (char& c : out) {
    c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  }
  return out;
}

std::string DumpMutDoc(yyjson_mut_doc* doc) {
  size_t len = 0;
  char* raw = yyjson_mut_write(doc, 0, &len);
  std::string out(raw != nullptr ? raw : "{}", raw != nullptr ? len : 2u);
  std::free(raw);
  yyjson_mut_doc_free(doc);
  return out;
}

std::filesystem::path MakeTempDir(std::string_view tag) {
  const auto nonce = static_cast<uint64_t>(
      std::chrono::steady_clock::now().time_since_epoch().count());
  const auto dir = std::filesystem::temp_directory_path() /
                   ("svpp_dev_mcp_r6_" + std::string(tag) + "_" + std::to_string(nonce));
  std::filesystem::create_directories(dir);
  return dir;
}

std::string MakeAnonArgs(std::string_view source, const std::vector<std::string>& denylist = {},
                         bool emit_gtest = false, std::string_view test_name = "ReducedRepro") {
  yyjson_mut_doc* doc = yyjson_mut_doc_new(nullptr);
  yyjson_mut_val* root = yyjson_mut_obj(doc);
  yyjson_mut_doc_set_root(doc, root);
  yyjson_mut_obj_add_strncpy(doc, root, "source", source.data(), source.size());
  if (!denylist.empty()) {
    yyjson_mut_val* arr = yyjson_mut_arr(doc);
    for (const std::string& d : denylist) {
      yyjson_mut_arr_add_strncpy(doc, arr, d.data(), d.size());
    }
    yyjson_mut_obj_add_val(doc, root, "denylist", arr);
  }
  if (emit_gtest) {
    yyjson_mut_obj_add_bool(doc, root, "emit_gtest", true);
    yyjson_mut_obj_add_strncpy(doc, root, "test_name", test_name.data(), test_name.size());
  }
  return DumpMutDoc(doc);
}

TEST(DevMcpRung6Test, ReducerIncludeDirHeaderSpanSafetyAndWallClockCap) {
  DevMcpServer server;
  const auto tmp_dir = MakeTempDir("inc_reduce");
  const auto hdr_file = tmp_dir / "defs.svh";
  {
    std::ofstream ofs(hdr_file);
    ofs << "module hdr_helper_mod;\n"
        << "  logic [7:0] hdr_unused_sig;\n"
        << "  initial hdr_unused_sig = 8'h55;\n"
        << "endmodule\n"
        << "`define HDR_TRIGGER_VAL 7\n"
        << "`define HDR_MACRO_VAR int hdr_macro_dead;\n";
  }

  const std::string main_sv = R"SV(
`include "defs.svh"

module unused_main_mod;
  int u0;
  int u1;
  initial begin
    u0 = 1;
    u1 = u0 + 2;
  end
endmodule

module top;
  `HDR_MACRO_VAR
  int dead_a;
  int dead_b;
  int trig;
  initial begin
    dead_a = 10;
    dead_b = 20;
    trig = `HDR_TRIGGER_VAL;
    assert (trig == 0) else $error("hdr_assert_hit");
    $finish;
  end
endmodule
)SV";

  // 1. Open session with `-I` include dir, reduce via session, and verify header/macro spans
  //    never slice or corrupt the main buffer while dead main-file items are pruned.
  {
    yyjson_mut_doc* odoc = yyjson_mut_doc_new(nullptr);
    yyjson_mut_val* oroot = yyjson_mut_obj(odoc);
    yyjson_mut_doc_set_root(odoc, oroot);
    yyjson_mut_obj_add_strncpy(odoc, oroot, "source", main_sv.data(), main_sv.size());
    yyjson_mut_val* incs = yyjson_mut_arr(odoc);
    const std::string inc_str = tmp_dir.string();
    yyjson_mut_arr_add_strncpy(odoc, incs, inc_str.data(), inc_str.size());
    yyjson_mut_obj_add_val(odoc, oroot, "includes", incs);
    ASSERT_TRUE(server.CallTool("svdev_open", DumpMutDoc(odoc)).has_value());
  }

  auto red = server.CallTool(
      "svdev_reduce_repro",
      R"({"predicate":{"kind":"assert_fail","match":"hdr_assert_hit"},"max_iterations":80,"max_wall_ms":30000})");
  ASSERT_TRUE(red.has_value()) << red.error().Format();
  {
    JsonDoc d(*red);
    ASSERT_NE(d.Root(), nullptr);
    EXPECT_TRUE(GetBool(d.Root(), "ok"));
    EXPECT_TRUE(GetBool(d.Root(), "predicate_verified"));
    EXPECT_FALSE(GetBool(d.Root(), "wall_time_exceeded"));
    const std::string reduced = GetStr(d.Root(), "reduced_source");
    EXPECT_NE(reduced.find("`include \"defs.svh\""), std::string::npos) << reduced;
    EXPECT_EQ(reduced.find("unused_main_mod"), std::string::npos) << reduced;
    EXPECT_EQ(reduced.find("dead_a"), std::string::npos) << reduced;
    EXPECT_LT(GetU64(d.Root(), "reduced_lines"), GetU64(d.Root(), "original_lines"));
  }

  // 2. Verify `max_wall_ms: 0` cleanly terminates on deadline and returns a valid candidate.
  {
    yyjson_mut_doc* rdoc = yyjson_mut_doc_new(nullptr);
    yyjson_mut_val* rroot = yyjson_mut_obj(rdoc);
    yyjson_mut_doc_set_root(rdoc, rroot);
    yyjson_mut_obj_add_strncpy(rdoc, rroot, "source", main_sv.data(), main_sv.size());
    yyjson_mut_val* incs = yyjson_mut_arr(rdoc);
    const std::string inc_str = tmp_dir.string();
    yyjson_mut_arr_add_strncpy(rdoc, incs, inc_str.data(), inc_str.size());
    yyjson_mut_obj_add_val(rdoc, rroot, "includes", incs);
    yyjson_mut_val* pred = yyjson_mut_obj(rdoc);
    yyjson_mut_obj_add_str(rdoc, pred, "kind", "assert_fail");
    yyjson_mut_obj_add_str(rdoc, pred, "match", "hdr_assert_hit");
    yyjson_mut_obj_add_val(rdoc, rroot, "predicate", pred);
    yyjson_mut_obj_add_uint(rdoc, rroot, "max_wall_ms", 0u);

    auto capped = server.CallTool("svdev_reduce_repro", DumpMutDoc(rdoc));
    ASSERT_TRUE(capped.has_value()) << capped.error().Format();
    JsonDoc d(*capped);
    ASSERT_NE(d.Root(), nullptr);
    EXPECT_TRUE(GetBool(d.Root(), "ok"));
    EXPECT_TRUE(GetBool(d.Root(), "predicate_verified"));
    EXPECT_TRUE(GetBool(d.Root(), "wall_time_exceeded"));
    EXPECT_EQ(GetU64(d.Root(), "iterations"), 0u);
    EXPECT_NE(GetStr(d.Root(), "reduced_source").find("`include \"defs.svh\""), std::string::npos);
  }

  std::error_code ec;
  std::filesystem::remove_all(tmp_dir, ec);
}

TEST(DevMcpRung6Test, ReducerForwardDeclItemSpanDoesNotSwallowNextBlock) {
  DevMcpServer server;

  // 1. Forward `typedef class` and `extern module` right before live `class` / `module` blocks.
  const std::string sv_fwd = R"SV(
extern module unused_ext_mod(input logic a);

module top;
  typedef class UnusedFwdClass;
  class TriggerBox;
    int val;
  endclass
  import "DPI-C" function void unused_dpi_fn();
  function int get_trigger();
    return 7;
  endfunction
  initial begin
    TriggerBox b;
    b = new();
    b.val = get_trigger();
    assert (b.val == 0) else $error("fwd_decl_hit");
    $finish;
  end
endmodule
)SV";

  yyjson_mut_doc* rdoc = yyjson_mut_doc_new(nullptr);
  yyjson_mut_val* rroot = yyjson_mut_obj(rdoc);
  yyjson_mut_doc_set_root(rdoc, rroot);
  yyjson_mut_obj_add_strncpy(rdoc, rroot, "source", sv_fwd.data(), sv_fwd.size());
  yyjson_mut_val* pred = yyjson_mut_obj(rdoc);
  yyjson_mut_obj_add_str(rdoc, pred, "kind", "assert_fail");
  yyjson_mut_obj_add_str(rdoc, pred, "match", "fwd_decl_hit");
  yyjson_mut_obj_add_val(rdoc, rroot, "predicate", pred);
  yyjson_mut_obj_add_uint(rdoc, rroot, "max_iterations", 80u);

  auto red = server.CallTool("svdev_reduce_repro", DumpMutDoc(rdoc));
  ASSERT_TRUE(red.has_value()) << red.error().Format();
  {
    JsonDoc d(*red);
    ASSERT_NE(d.Root(), nullptr);
    EXPECT_TRUE(GetBool(d.Root(), "predicate_verified"));
    const std::string reduced = GetStr(d.Root(), "reduced_source");
    // Dead forward declarations must be pruned cleanly without swallowing TriggerBox/get_trigger.
    EXPECT_EQ(reduced.find("unused_ext_mod"), std::string::npos) << reduced;
    EXPECT_EQ(reduced.find("UnusedFwdClass"), std::string::npos) << reduced;
    EXPECT_EQ(reduced.find("unused_dpi_fn"), std::string::npos) << reduced;
    EXPECT_NE(reduced.find("class TriggerBox"), std::string::npos) << reduced;
    EXPECT_NE(reduced.find("function int get_trigger"), std::string::npos) << reduced;
  }

  // 2. `extern function void f();` immediately before a `function` whose body carries the
  //    parse error: if `ScanTokenItemSpan` swallowed through `endfunction`, deleting the extern
  //    declaration would drop the parse error and fail the predicate.
  const std::string sv_ext_fn = R"SV(
module top;
  extern function void unused_ext_f();
  function int needed_fn();
    int bad_val = ;
    return bad_val;
  endfunction
endmodule
)SV";
  yyjson_mut_doc* pdoc = yyjson_mut_doc_new(nullptr);
  yyjson_mut_val* proot = yyjson_mut_obj(pdoc);
  yyjson_mut_doc_set_root(pdoc, proot);
  yyjson_mut_obj_add_strncpy(pdoc, proot, "source", sv_ext_fn.data(), sv_ext_fn.size());
  yyjson_mut_val* ppred = yyjson_mut_obj(pdoc);
  yyjson_mut_obj_add_str(pdoc, ppred, "kind", "parse_error");
  yyjson_mut_obj_add_val(pdoc, proot, "predicate", ppred);
  yyjson_mut_obj_add_uint(pdoc, proot, "max_iterations", 40u);

  auto pred_res = server.CallTool("svdev_reduce_repro", DumpMutDoc(pdoc));
  ASSERT_TRUE(pred_res.has_value()) << pred_res.error().Format();
  {
    JsonDoc d(*pred_res);
    EXPECT_TRUE(GetBool(d.Root(), "predicate_verified"));
    const std::string reduced = GetStr(d.Root(), "reduced_source");
    EXPECT_EQ(reduced.find("unused_ext_f"), std::string::npos) << reduced;
    EXPECT_NE(reduced.find("needed_fn"), std::string::npos) << reduced;
  }
}

TEST(DevMcpRung6Test, AnonymizerStripsAttributesAndInsertsSafeSpace) {
  DevMcpServer server;
  const std::string sv = R"SV(
(* secret_attr = "corp", proprietary_tag = 42 *)
module secret_mod;
  logic(* keep_secret = "corp_net" *)sig_a;
  logic [7:0] (* internal_attr = "proj_x" *) sig_b;
  initial begin
    sig_a = 1'b1;
    sig_b = 8'hAA;
  end
endmodule
)SV";

  auto res = server.CallTool("svdev_anonymize_sv", MakeAnonArgs(sv, {"corp", "proprietary"}));
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  JsonDoc d(*res);
  ASSERT_NE(d.Root(), nullptr);
  EXPECT_TRUE(GetBool(d.Root(), "ok")) << *res;
  EXPECT_TRUE(GetBool(d.Root(), "leak_gate_passed")) << *res;
  EXPECT_TRUE(GetBool(d.Root(), "parses_cleanly")) << *res;
  EXPECT_EQ(yyjson_arr_size(yyjson_obj_get(d.Root(), "leaks")), 0u);

  const std::string out_sv = GetStr(d.Root(), "anonymized_source");
  EXPECT_EQ(out_sv.find("(*"), std::string::npos) << out_sv;
  EXPECT_EQ(out_sv.find("*)"), std::string::npos) << out_sv;
  EXPECT_EQ(ToLower(out_sv).find("secret_attr"), std::string::npos) << out_sv;
  EXPECT_EQ(ToLower(out_sv).find("corp"), std::string::npos) << out_sv;
  EXPECT_EQ(ToLower(out_sv).find("keep_secret"), std::string::npos) << out_sv;
  EXPECT_NE(out_sv.find("logic id_"), std::string::npos) << out_sv;
}

TEST(DevMcpRung6Test, AnonymizerCaseInsensitiveScrubbingAndLeakGate) {
  DevMcpServer server;
  const std::string sv = R"SV(
module SECRET_CHIP_TOP;
  logic [7:0] priv_dma_cfg;
  initial begin
    priv_dma_cfg = 8'h5A;
    $display("u1=/USERS/Alice/rtl/top.sv u2=/home/bob/work u3=/opt/eda/bin u4=/custom_nfs/proj/a.sv");
    $display("w1=C:\\Work\\Chip\\rtl.sv w2=d:/Proj/Sim/run.log");
    $display("unc1=\\\\srv01\\share_dir\\file.sv unc2=\\srv02\share2\x.sv");
    $display("mail=Dev.User@CORP.INTERNAL ip=10.20.30.40:8080");
    $display("h1=HOST.CORP.LOCAL h2=foo.INTERNAL/bar h3=build.corp:8080 keep=cfg.com_mode");
    $display("id1=init_SECRET_CHIP_TOP_v2 id2=secret_chip_top id3=PRIV_DMA_CFG");
    $finish;
  end
endmodule
)SV";

  auto res = server.CallTool("svdev_anonymize_sv", MakeAnonArgs(sv));
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  JsonDoc d(*res);
  ASSERT_NE(d.Root(), nullptr);
  EXPECT_TRUE(GetBool(d.Root(), "ok")) << *res;
  EXPECT_TRUE(GetBool(d.Root(), "leak_gate_passed")) << *res;
  EXPECT_TRUE(GetBool(d.Root(), "parses_cleanly")) << *res;
  EXPECT_EQ(yyjson_arr_size(yyjson_obj_get(d.Root(), "leaks")), 0u);

  const std::string out_sv = GetStr(d.Root(), "anonymized_source");
  const std::string low_out = ToLower(out_sv);
  for (std::string_view forbidden :
       {"/users/alice", "/home/bob", "/opt/eda", "/custom_nfs/proj", "c:\\\\work", "d:/proj",
        "srv01", "srv02", "dev.user", "corp.internal", "10.20.30.40", "host.corp.local",
        "foo.internal", "build.corp", "secret_chip_top", "priv_dma_cfg"}) {
    EXPECT_EQ(low_out.find(forbidden), std::string::npos)
        << "forbidden leaked: " << forbidden << "\n"
        << out_sv;
  }
  // Ensure TLD right-boundary check does not corrupt `.com_mode`.
  EXPECT_NE(out_sv.find("cfg.com_mode"), std::string::npos) << out_sv;

  // Verify case-insensitive Leak Gate rejects a forbidden term matching an SV keyword.
  auto deny_res = server.CallTool("svdev_anonymize_sv", MakeAnonArgs("module m; endmodule\n", {"MODULE"}));
  ASSERT_TRUE(deny_res.has_value()) << deny_res.error().Format();
  JsonDoc dd(*deny_res);
  EXPECT_FALSE(GetBool(dd.Root(), "leak_gate_passed"));
  EXPECT_FALSE(GetBool(dd.Root(), "ok"));
  EXPECT_GE(yyjson_arr_size(yyjson_obj_get(dd.Root(), "leaks")), 1u);
}

TEST(DevMcpRung6Test, AnonymizerPreExistingId0CollisionAvoidance) {
  DevMcpServer server;
  const std::string sv = R"SV(
module top_mod;
  logic [7:0] id_0;
  logic [7:0] id_1;
  logic [7:0] alpha_sig;
  initial begin
    id_0 = 8'd1;
    id_1 = 8'd2;
    alpha_sig = id_0 + id_1;
  end
endmodule
)SV";

  auto res = server.CallTool("svdev_anonymize_sv", MakeAnonArgs(sv));
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  JsonDoc d(*res);
  ASSERT_NE(d.Root(), nullptr);
  EXPECT_TRUE(GetBool(d.Root(), "ok")) << *res;
  EXPECT_TRUE(GetBool(d.Root(), "leak_gate_passed")) << *res;
  EXPECT_TRUE(GetBool(d.Root(), "parses_cleanly")) << *res;
  EXPECT_EQ(GetU64(d.Root(), "rename_map_count"), 4u);

  const std::string out_sv = GetStr(d.Root(), "anonymized_source");
  EXPECT_EQ(out_sv.find("id_0"), std::string::npos) << out_sv;
  EXPECT_EQ(out_sv.find("id_1"), std::string::npos) << out_sv;
  EXPECT_NE(out_sv.find("id_2"), std::string::npos) << out_sv;
  EXPECT_NE(out_sv.find("id_5"), std::string::npos) << out_sv;

  // Mixed/uppercase `ID_0` and `Id_2` must also be reserved case-insensitively so the
  // case-insensitive leak gate never sees a synthesized `id_0` or `id_2` collide with input.
  const std::string sv_ci = R"SV(
module ID_0;
  logic [7:0] a;
  logic [7:0] b;
  logic [7:0] Id_2;
  initial begin
    a = 8'd1;
    b = 8'd2;
    Id_2 = a + b;
  end
endmodule
)SV";
  auto res_ci = server.CallTool("svdev_anonymize_sv", MakeAnonArgs(sv_ci));
  ASSERT_TRUE(res_ci.has_value()) << res_ci.error().Format();
  JsonDoc d_ci(*res_ci);
  ASSERT_NE(d_ci.Root(), nullptr);
  EXPECT_TRUE(GetBool(d_ci.Root(), "ok")) << *res_ci;
  EXPECT_TRUE(GetBool(d_ci.Root(), "leak_gate_passed")) << *res_ci;
  EXPECT_TRUE(GetBool(d_ci.Root(), "parses_cleanly")) << *res_ci;
  const std::string out_ci = GetStr(d_ci.Root(), "anonymized_source");
  EXPECT_EQ(out_ci.find("id_0"), std::string::npos) << out_ci;
  EXPECT_EQ(out_ci.find("id_2"), std::string::npos) << out_ci;
}

TEST(DevMcpRung6Test, AnonymizerDirectivesBlockCommentsEscapedIdentsAndStringEscapes) {
  DevMcpServer server;
  const std::string sv = R"SV(
`default_nettype none
`unconnected_drive pull0
`timescale 1 ns / 1 ps
`define STR_WRAP(arg) `"arg`"
`define CAT_TWO(a, b) a``b
module tok_test;
  int/*secret_comment*/my_var;
  int \std ;
  initial begin
    my_var = 1;
    \std = my_var;
    $display("say \"hello\" /Users/alice/secret \"world\" \\");
  end
endmodule
`nounconnected_drive
`default_nettype wire
)SV";

  auto res = server.CallTool("svdev_anonymize_sv", MakeAnonArgs(sv));
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  JsonDoc d(*res);
  ASSERT_NE(d.Root(), nullptr);
  EXPECT_TRUE(GetBool(d.Root(), "ok")) << *res;
  EXPECT_TRUE(GetBool(d.Root(), "leak_gate_passed")) << *res;
  EXPECT_TRUE(GetBool(d.Root(), "parses_cleanly")) << *res;

  const std::string out_sv = GetStr(d.Root(), "anonymized_source");
  EXPECT_NE(out_sv.find("`default_nettype none"), std::string::npos) << out_sv;
  EXPECT_NE(out_sv.find("`unconnected_drive pull0"), std::string::npos) << out_sv;
  EXPECT_NE(out_sv.find("`nounconnected_drive"), std::string::npos) << out_sv;
  EXPECT_NE(out_sv.find("`default_nettype wire"), std::string::npos) << out_sv;
  EXPECT_NE(out_sv.find("`\""), std::string::npos) << out_sv;
  EXPECT_NE(out_sv.find("``"), std::string::npos) << out_sv;
  EXPECT_EQ(out_sv.find("secret_comment"), std::string::npos) << out_sv;
  EXPECT_NE(out_sv.find("int id_"), std::string::npos) << out_sv;
  EXPECT_NE(out_sv.find("\\std "), std::string::npos) << out_sv;
  EXPECT_EQ(ToLower(out_sv).find("/users/alice"), std::string::npos) << out_sv;
  EXPECT_NE(out_sv.find(R"("say \"hello\" <redacted_path> \"world\" \\")"), std::string::npos)
      << out_sv;
}

TEST(DevMcpRung6Test, AnonymizerGtestSnippetAvoidsRawStringDelimiterInjection) {
  DevMcpServer server;

  // Case 1: anonymized SV contains literal `)SV"` at end of string literal -> must pick `SV0`.
  const std::string sv1 = R"DELIM(
module delim_case_1;
  initial begin
    $display("trap)SV");
  end
endmodule
)DELIM";
  auto res1 = server.CallTool("svdev_anonymize_sv", MakeAnonArgs(sv1, {}, true, "DelimOne"));
  ASSERT_TRUE(res1.has_value()) << res1.error().Format();
  {
    JsonDoc d(*res1);
    ASSERT_NE(d.Root(), nullptr);
    EXPECT_TRUE(GetBool(d.Root(), "ok")) << *res1;
    const std::string gtest = GetStr(d.Root(), "gtest_snippet");
    EXPECT_EQ(gtest.find("R\"SV("), std::string::npos) << gtest;
    EXPECT_NE(gtest.find("R\"SV0(\n"), std::string::npos) << gtest;
    EXPECT_NE(gtest.find(")SV0\";"), std::string::npos) << gtest;
  }

  // Case 2: anonymized SV contains both `)SV"` and `)SV0"` -> must pick `SV1`.
  const std::string sv2 = R"DELIM(
module delim_case_2;
  initial begin
    $display("a)SV", "b)SV0");
  end
endmodule
)DELIM";
  auto res2 = server.CallTool("svdev_anonymize_sv", MakeAnonArgs(sv2, {}, true, "DelimTwo"));
  ASSERT_TRUE(res2.has_value()) << res2.error().Format();
  {
    JsonDoc d(*res2);
    ASSERT_NE(d.Root(), nullptr);
    EXPECT_TRUE(GetBool(d.Root(), "ok")) << *res2;
    const std::string gtest = GetStr(d.Root(), "gtest_snippet");
    EXPECT_NE(gtest.find("R\"SV1(\n"), std::string::npos) << gtest;
    EXPECT_NE(gtest.find(")SV1\";"), std::string::npos) << gtest;
  }
}

}  // namespace
