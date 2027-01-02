// =============================================================================
// svpp_ir_cache_gls_gateswitch_test.cpp — `.ircache` v17 GLS, Gate/Switch,
//                                         Wide Logic4, Deep Tree & Bounds Suite
// =============================================================================
//
// Covers:
//   - Full `GlsTimingIR` (combinational & sequential UDPs, specify paths with
//     `if`/edge/`PATHPULSE$`/`pulsestyle_ondetect`, timing checks with notifiers
//     and negative limits) round-trip + deterministic SHA-256 + bit-exact
//     simulation equivalence (direct vs `.ircache` load).
//   - Full `GateSwitchIR` (MOS/resistive/bidirectional switches, `pullup`/
//     `pulldown`, `alias`, `array_bridges`, `net_meta` / `trireg`, `driver_meta`
//     strength/delays, and lookup maps) round-trip + deterministic SHA-256 +
//     bit-exact simulation equivalence.
//   - `signal_packed_dims`, `SimArray::dims`, `ClassFieldMeta::unpacked_dims`,
//     and `DpiStructFieldLayout::unpacked_dims` lossless round-trip.
//   - Wide `Logic4` (> 4096 words, 200,000-bit 4-state vector) round-trip.
//   - Deeply nested expression and statement trees (depth 400 > legacy 256 cap).
//   - Malformed / truncated / out-of-bounds / OOM-bomb `.ircache` rejection.
//   - Actionable `.ircache` save error reporting on invalid/unwritable paths.
// =============================================================================

#include <gtest/gtest.h>

#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include "svpp/base/error.hpp"
#include "svpp/base/logic4.hpp"
#include "svpp/frontend/lower.hpp"
#include "svpp/ir/design.hpp"
#include "svpp/sim/ir_cache_codegen.hpp"
#include "svpp/sim/kernel.hpp"

namespace {

using svpp::ArrayId;
using svpp::Bit4;
using svpp::DriverId;
using svpp::ErrorCode;
using svpp::Logic4;
using svpp::NetId;
using svpp::NetKind;
using svpp::ProcessId;
using svpp::ScopeId;
using svpp::SignalId;
using svpp::sim::ComputeSha256Hex;
using svpp::sim::IrCacheMetadata;
using svpp::sim::kIrCacheLayoutFingerprint;
using svpp::sim::kIrCacheSchemaVersion;
using svpp::sim::LoadSimDesignCache;
using svpp::sim::SaveSimDesignCache;

struct ScopedTempDir {
  std::filesystem::path dir;
  explicit ScopedTempDir(std::string_view tag) {
    static std::atomic<uint64_t> seq{0u};
    const auto stamp =
        static_cast<uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count());
    std::error_code ec;
    dir = std::filesystem::temp_directory_path(ec) /
          ("svpp_ircache_v17_" + std::string(tag) + "_" + std::to_string(stamp) + "_" +
           std::to_string(seq.fetch_add(1u, std::memory_order_relaxed)));
    (void)std::filesystem::create_directories(dir, ec);
  }
  ~ScopedTempDir() {
    std::error_code ec;
    (void)std::filesystem::remove_all(dir, ec);
  }
};

struct SimOutcome {
  std::string stdout_text;
  uint64_t sim_time = 0u;
  uint64_t tchk_violations = 0u;
  uint64_t udp_evals = 0u;
  uint64_t path_events = 0u;
};

SimOutcome RunDesign(const svpp::ir::SimDesign& design) {
  svpp::sim::SimOptions opts;
  opts.max_time = 200'000u;
  svpp::sim::Kernel kernel(design, std::move(opts));
  auto r = kernel.Run();
  EXPECT_TRUE(r.has_value()) << (r.has_value() ? "" : r.error().Format());
  if (!r.has_value()) {
    return {};
  }
  const auto st = kernel.GlsStats();
  return SimOutcome{
      .stdout_text = r->stdout_text,
      .sim_time = r->end_time,
      .tchk_violations = st.timing_violations,
      .udp_evals = st.udp_evaluations,
      .path_events = st.path_delays_scheduled,
  };
}

void PushU32(std::vector<uint8_t>& b, uint32_t v) {
  for (uint32_t i = 0; i < 4u; ++i) {
    b.push_back(static_cast<uint8_t>((v >> (i * 8u)) & 0xFFu));
  }
}

void PushU64(std::vector<uint8_t>& b, uint64_t v) {
  for (uint32_t i = 0; i < 8u; ++i) {
    b.push_back(static_cast<uint8_t>((v >> (i * 8u)) & 0xFFu));
  }
}

void PushStr(std::vector<uint8_t>& b, std::string_view s) {
  PushU32(b, static_cast<uint32_t>(s.size()));
  b.insert(b.end(), s.begin(), s.end());
}

void WriteCraftedV17Cache(const std::filesystem::path& path, std::string_view fp,
                          const std::vector<uint8_t>& payload) {
  std::vector<uint8_t> digest_in;
  PushU32(digest_in, kIrCacheSchemaVersion);
  PushU64(digest_in, kIrCacheLayoutFingerprint);
  PushStr(digest_in, fp);
  digest_in.insert(digest_in.end(), payload.begin(), payload.end());
  const std::string hex = ComputeSha256Hex(digest_in);
  ASSERT_EQ(hex.size(), 64u);
  auto nibble = [](char c) -> uint8_t {
    return (c >= '0' && c <= '9') ? static_cast<uint8_t>(c - '0')
                                  : static_cast<uint8_t>(10 + (c - 'a'));
  };
  std::array<uint8_t, 32> digest{};
  for (size_t i = 0; i < 32u; ++i) {
    digest[i] = static_cast<uint8_t>((nibble(hex[i * 2u]) << 4u) | nibble(hex[i * 2u + 1u]));
  }
  std::vector<uint8_t> raw = {'S', 'V', 'I', 'R', 0x02, 0x00, 0x00, 0x00};
  PushU32(raw, kIrCacheSchemaVersion);
  PushU64(raw, static_cast<uint64_t>(payload.size()));
  raw.insert(raw.end(), digest.begin(), digest.end());
  PushStr(raw, fp);
  raw.insert(raw.end(), payload.begin(), payload.end());
  std::ofstream ofs(path, std::ios::binary | std::ios::trunc);
  ASSERT_TRUE(ofs.is_open());
  ofs.write(reinterpret_cast<const char*>(raw.data()), static_cast<std::streamsize>(raw.size()));
  ASSERT_TRUE(ofs.good());
}

// =============================================================================
// 1. Full GlsTimingIR Round-Trip + Bit-Exact Simulation Equivalence
// =============================================================================

TEST(SvppIrCacheGlsGateSwitchTest, FullGlsTimingCodecAndSimEquivalence) {
  constexpr std::string_view kSv = R"sv(
`timescale 1ns/1ns
primitive comb_and_udp (y, a, b);
  output y;
  input a, b;
  table
    0 ? : 0;
    ? 0 : 0;
    1 1 : 1;
  endtable
endprimitive

primitive seq_dff_udp (q, clk, d, notif);
  output reg q;
  input clk, d, notif;
  initial q = 1'b0;
  table
    // clk  d  notif : q : q_next
       (01) 0    ?   : ? : 0;
       (01) 1    ?   : ? : 1;
       (0?) 0    ?   : 0 : 0;
       (0?) 1    ?   : 1 : 1;
       (?0) ?    ?   : ? : -;
        ?  (??)  ?   : ? : -;
        ?   ?    *   : ? : x;
  endtable
endprimitive

module gls_cell (input wire clk, input wire d, input wire en, output wire q, output wire y);
  reg notifier = 1'b0;
  wire q_int, y_int;
  comb_and_udp u_comb (y_int, d, en);
  seq_dff_udp  u_dff  (q_int, clk, d, notifier);
  buf u_bq (q, q_int);
  buf u_by (y, y_int);
  specify
    specparam PATHPULSE$ = (1, 2);
    pulsestyle_ondetect q;
    if (en) (d => y) = (2, 3);
    (posedge clk => (q : d)) = (4, 5);
    $setuphold(posedge clk, d, 3, 2, notifier);
    $width(posedge clk, 4, 0, notifier);
  endspecify
endmodule

module top;
  reg clk = 1'b0, d = 1'b0, en = 1'b1;
  wire q, y;
  gls_cell dut (.clk(clk), .d(d), .en(en), .q(q), .y(y));
  initial begin
    #10 d = 1'b1;
    #5  clk = 1'b1;
    #10 $display("T=%0t q=%b y=%b", $time, q, y);
    #5  clk = 1'b0;
    #10 d = 1'b0;
    #1  clk = 1'b1;  // Deliberate setup violation to toggle notifier
    #10 $display("T=%0t q=%b y=%b", $time, q, y);
    $finish;
  end
endmodule
)sv";

  auto compiled = svpp::frontend::CompileString("gls_rt.sv", std::string(kSv));
  ASSERT_TRUE(compiled.has_value()) << compiled.error().Format();
  const svpp::ir::SimDesign& orig = *compiled;
  ASSERT_EQ(orig.gls.udp_defs.size(), 2u);
  ASSERT_EQ(orig.gls.udp_instances.size(), 2u);
  ASSERT_FALSE(orig.gls.specify_paths.empty());
  ASSERT_FALSE(orig.gls.timing_checks.empty());
  ASSERT_EQ(orig.gls.udp_def_by_name.size(), 2u);

  ScopedTempDir tmp("gls_rt");
  const auto p1 = tmp.dir / "gls1.ircache";
  const auto p2 = tmp.dir / "gls2.ircache";
  const std::string fp = ComputeSha256Hex(kSv);

  auto s1 = SaveSimDesignCache(orig, p1, fp);
  ASSERT_TRUE(s1.has_value()) << s1.error().Format();
  EXPECT_EQ(s1->schema_version, 19u);
  EXPECT_EQ(s1->schema_version, kIrCacheSchemaVersion);

  IrCacheMetadata meta;
  auto loaded = LoadSimDesignCache(p1, fp, &meta);
  ASSERT_TRUE(loaded.has_value()) << loaded.error().Format();
  EXPECT_EQ(meta.schema_version, 19u);

  // Verify structural GLS fields preserved losslessly.
  EXPECT_EQ(loaded->gls.udp_defs.size(), orig.gls.udp_defs.size());
  EXPECT_EQ(loaded->gls.udp_instances.size(), orig.gls.udp_instances.size());
  EXPECT_EQ(loaded->gls.specify_paths.size(), orig.gls.specify_paths.size());
  EXPECT_EQ(loaded->gls.timing_checks.size(), orig.gls.timing_checks.size());
  EXPECT_EQ(loaded->gls.udp_def_by_name, orig.gls.udp_def_by_name);

  // Deterministic re-save SHA-256 identity.
  auto s2 = SaveSimDesignCache(*loaded, p2, fp);
  ASSERT_TRUE(s2.has_value()) << s2.error().Format();
  EXPECT_EQ(s2->content_sha256, s1->content_sha256);

  // Bit-exact simulation equivalence between direct elaboration and `.ircache` load.
  const SimOutcome ref_out = RunDesign(orig);
  const SimOutcome cache_out = RunDesign(*loaded);
  EXPECT_EQ(cache_out.stdout_text, ref_out.stdout_text);
  EXPECT_EQ(cache_out.sim_time, ref_out.sim_time);
  EXPECT_EQ(cache_out.tchk_violations, ref_out.tchk_violations);
  EXPECT_EQ(cache_out.udp_evals, ref_out.udp_evals);
  EXPECT_EQ(cache_out.path_events, ref_out.path_events);
  EXPECT_GT(cache_out.tchk_violations, 0u);
  EXPECT_GT(cache_out.udp_evals, 0u);
}

// =============================================================================
// 2. Full GateSwitchIR Round-Trip + Bit-Exact Simulation Equivalence
// =============================================================================

TEST(SvppIrCacheGlsGateSwitchTest, FullGateSwitchCodecAndSimEquivalence) {
  constexpr std::string_view kSv = R"sv(
`timescale 1ns/1ns
module top;
  reg drv_in = 1'b0, ctrl = 1'b0, tctrl = 1'b0;
  wire n_out, rn_out, pu_w, pd_w, a_net, b_net, t_a, t_b;
  wire #2 delayed_net;
  trireg (large) #(1, 1, 8) cap_net;
  wire arr_net [0:1];

  nmos   #(1, 2, 1) u_nmos  (n_out, drv_in, ctrl);
  rnmos             u_rnmos (rn_out, drv_in, ctrl);
  tranif1           u_tran  (t_a, t_b, tctrl);
  pullup   (pull1)  u_pu    (pu_w);
  pulldown (weak0)  u_pd    (pd_w);
  alias a_net = b_net;
  alias arr_net[0] = a_net;

  assign (strong0, pull1) #(1, 2) delayed_net = drv_in;
  bufif1 #(1, 1, 1) u_cap_drv (cap_net, drv_in, ctrl);
  assign (strong0, strong1) t_a = ctrl ? drv_in : 1'bz;
  assign a_net = drv_in;

  initial begin
    #1  $display("S0 pu=%b pd=%b a=%b b=%b arr0=%b", pu_w, pd_w, a_net, b_net, arr_net[0]);
    #2  drv_in = 1'b1; ctrl = 1'b1; tctrl = 1'b1;
    #5  $display("S1 n=%b rn=%b tb=%b del=%b cap=%b a=%b b=%b arr0=%b",
                 n_out, rn_out, t_b, delayed_net, cap_net, a_net, b_net, arr_net[0]);
    #2  ctrl = 1'b0;
    #3  $display("S2 cap_hold=%b", cap_net);
    #12 $display("S3 cap_decay=%b", cap_net);
    $finish;
  end
endmodule
)sv";

  auto compiled = svpp::frontend::CompileString("gate_switch_rt.sv", std::string(kSv));
  ASSERT_TRUE(compiled.has_value()) << compiled.error().Format();
  const svpp::ir::SimDesign& orig = *compiled;
  ASSERT_TRUE(orig.gate_switch.HasActiveFeatures());
  ASSERT_FALSE(orig.gate_switch.switches.empty());
  ASSERT_FALSE(orig.gate_switch.pulls.empty());
  ASSERT_FALSE(orig.gate_switch.aliases.empty());
  ASSERT_FALSE(orig.gate_switch.array_bridges.empty());
  ASSERT_FALSE(orig.gate_switch.net_meta.empty());
  ASSERT_FALSE(orig.gate_switch.driver_meta.empty());
  ASSERT_FALSE(orig.gate_switch.net_meta_by_net.empty());
  ASSERT_FALSE(orig.gate_switch.driver_meta_by_key.empty());

  ScopedTempDir tmp("gs_rt");
  const auto p1 = tmp.dir / "gs1.ircache";
  const auto p2 = tmp.dir / "gs2.ircache";
  const std::string fp = ComputeSha256Hex(kSv);

  auto s1 = SaveSimDesignCache(orig, p1, fp);
  ASSERT_TRUE(s1.has_value()) << s1.error().Format();
  auto loaded = LoadSimDesignCache(p1, fp);
  ASSERT_TRUE(loaded.has_value()) << loaded.error().Format();

  EXPECT_EQ(loaded->gate_switch.switches.size(), orig.gate_switch.switches.size());
  EXPECT_EQ(loaded->gate_switch.pulls.size(), orig.gate_switch.pulls.size());
  EXPECT_EQ(loaded->gate_switch.aliases.size(), orig.gate_switch.aliases.size());
  EXPECT_EQ(loaded->gate_switch.array_bridges.size(), orig.gate_switch.array_bridges.size());
  EXPECT_EQ(loaded->gate_switch.net_meta.size(), orig.gate_switch.net_meta.size());
  EXPECT_EQ(loaded->gate_switch.driver_meta.size(), orig.gate_switch.driver_meta.size());
  EXPECT_EQ(loaded->gate_switch.net_meta_by_net, orig.gate_switch.net_meta_by_net);
  EXPECT_EQ(loaded->gate_switch.driver_meta_by_key, orig.gate_switch.driver_meta_by_key);
  EXPECT_EQ(loaded->gate_switch.driver_meta_by_proc, orig.gate_switch.driver_meta_by_proc);

  auto s2 = SaveSimDesignCache(*loaded, p2, fp);
  ASSERT_TRUE(s2.has_value()) << s2.error().Format();
  EXPECT_EQ(s2->content_sha256, s1->content_sha256);

  const SimOutcome ref_out = RunDesign(orig);
  const SimOutcome cache_out = RunDesign(*loaded);
  EXPECT_EQ(cache_out.stdout_text, ref_out.stdout_text);
  EXPECT_EQ(cache_out.sim_time, ref_out.sim_time);
  EXPECT_NE(cache_out.stdout_text.find("S0 pu=1 pd=0"), std::string::npos);
  EXPECT_NE(cache_out.stdout_text.find("S1 n=1 rn=1 tb=1 del=1 cap=1 a=1 b=1 arr0=1"),
            std::string::npos);
}

// =============================================================================
// 3. Packed & Unpacked Dimensions Round-Trip (signal_packed_dims, SimArray, Class, DPI)
// =============================================================================

TEST(SvppIrCacheGlsGateSwitchTest, PackedAndUnpackedDimsCodec) {
  constexpr std::string_view kSv = R"sv(
class pkt_c;
  logic [7:0] grid [0:1][2:0];
  int         dyn_q [0:2][$];
endclass

module top;
  logic [3:0][7:0] packed_mat;
  logic [15:0]     unpacked_arr [0:3][1:2];
  pkt_c p;
  initial begin
    p = new();
    packed_mat = 32'hA5B6_C7D8;
    unpacked_arr[2][1] = 16'h1234;
    p.grid[1][2] = 8'h5A;
    $display("DIMS=%h %h %h", packed_mat, unpacked_arr[2][1], p.grid[1][2]);
    $finish;
  end
endmodule
)sv";

  auto compiled = svpp::frontend::CompileString("dims_rt.sv", std::string(kSv));
  ASSERT_TRUE(compiled.has_value()) << compiled.error().Format();
  const svpp::ir::SimDesign& orig = *compiled;
  ASSERT_FALSE(orig.signal_packed_dims.empty());
  ASSERT_FALSE(orig.arrays.empty());
  ASSERT_FALSE(orig.classes.empty());

  ScopedTempDir tmp("dims_rt");
  const auto p = tmp.dir / "dims.ircache";
  const std::string fp = ComputeSha256Hex(kSv);
  ASSERT_TRUE(SaveSimDesignCache(orig, p, fp).has_value());
  auto loaded = LoadSimDesignCache(p, fp);
  ASSERT_TRUE(loaded.has_value()) << loaded.error().Format();

  EXPECT_EQ(loaded->signal_packed_dims, orig.signal_packed_dims);
  ASSERT_EQ(loaded->arrays.size(), orig.arrays.size());
  for (size_t i = 0; i < orig.arrays.size(); ++i) {
    ASSERT_EQ(loaded->arrays[i].dims.size(), orig.arrays[i].dims.size());
    for (size_t j = 0; j < orig.arrays[i].dims.size(); ++j) {
      EXPECT_EQ(loaded->arrays[i].dims[j].left, orig.arrays[i].dims[j].left);
      EXPECT_EQ(loaded->arrays[i].dims[j].right, orig.arrays[i].dims[j].right);
      EXPECT_EQ(loaded->arrays[i].dims[j].count, orig.arrays[i].dims[j].count);
    }
  }
  ASSERT_EQ(loaded->classes.size(), orig.classes.size());
  for (size_t ci = 0; ci < orig.classes.size(); ++ci) {
    ASSERT_EQ(loaded->classes[ci].fields.size(), orig.classes[ci].fields.size());
    for (size_t fi = 0; fi < orig.classes[ci].fields.size(); ++fi) {
      const auto& of = orig.classes[ci].fields[fi].unpacked_dims;
      const auto& lf = loaded->classes[ci].fields[fi].unpacked_dims;
      ASSERT_EQ(lf.size(), of.size());
      for (size_t di = 0; di < of.size(); ++di) {
        EXPECT_EQ(lf[di].kind, of[di].kind);
        EXPECT_EQ(lf[di].fixed_size, of[di].fixed_size);
        EXPECT_EQ(lf[di].fixed_lo, of[di].fixed_lo);
        EXPECT_EQ(lf[di].fixed_descending, of[di].fixed_descending);
      }
    }
  }
  EXPECT_EQ(RunDesign(*loaded).stdout_text, RunDesign(orig).stdout_text);
}

// =============================================================================
// 4. Wide Logic4 (> 4096 words, 200,000 bits) Round-Trip
// =============================================================================

TEST(SvppIrCacheGlsGateSwitchTest, WideLogic4Over4096WordsReloadsLosslessly) {
  constexpr uint32_t kWideBits = 200'000u;  // 6,250 32-bit words (> legacy 4096 cap)
  const uint32_t wc = svpp::WordCount(kWideBits);
  ASSERT_GT(wc, 4096u);

  std::vector<uint32_t> val_words(wc, 0u);
  std::vector<uint32_t> xz_words(wc, 0u);
  for (uint32_t i = 0; i < wc; ++i) {
    val_words[i] = 0xA5A5'0000u ^ (i * 2654435761u);
    xz_words[i] = (i % 7u == 0u) ? 0x0F0F'0F0Fu : 0u;
  }
  const uint32_t top_mask = svpp::TopWordMask(kWideBits);
  val_words.back() &= top_mask;
  xz_words.back() &= top_mask;
  const Logic4 wide_val = Logic4::FromPlanesSpan(kWideBits, /*is_signed=*/true, val_words, xz_words);

  svpp::ir::SimDesign design;
  svpp::ir::SimScope sc;
  sc.id = ScopeId(0);
  sc.name = "top";
  sc.full_path = "top";
  sc.module_name = "top";
  sc.signals.push_back(SignalId(0));
  design.scopes.push_back(std::move(sc));

  svpp::ir::SimSignal sig;
  sig.id = SignalId(0);
  sig.scope = ScopeId(0);
  sig.name = "wide_bus";
  sig.full_path = "top.wide_bus";
  sig.width = kWideBits;
  sig.msb = static_cast<int32_t>(kWideBits - 1u);
  sig.lsb = 0;
  sig.is_signed = true;
  sig.four_state = true;
  sig.init_val = wide_val;
  design.signals.push_back(std::move(sig));
  design.RebuildPathIndices();

  ScopedTempDir tmp("wide_logic4");
  const auto cache_path = tmp.dir / "wide.ircache";
  const std::string fp = "wide_logic4_fp";
  auto saved = SaveSimDesignCache(design, cache_path, fp);
  ASSERT_TRUE(saved.has_value()) << saved.error().Format();

  auto loaded = LoadSimDesignCache(cache_path, fp);
  ASSERT_TRUE(loaded.has_value()) << loaded.error().Format();
  ASSERT_EQ(loaded->signals.size(), 1u);
  const Logic4& got = loaded->signals[0].init_val;
  EXPECT_EQ(got.Width(), kWideBits);
  EXPECT_TRUE(got.IsSigned());
  EXPECT_EQ(std::vector<uint32_t>(got.ValWords().begin(), got.ValWords().end()), val_words);
  EXPECT_EQ(std::vector<uint32_t>(got.XzWords().begin(), got.XzWords().end()), xz_words);
}

// =============================================================================
// 5. Deeply Nested Expression & Statement Tree (Depth 400 > Legacy 256 Cap)
// =============================================================================

TEST(SvppIrCacheGlsGateSwitchTest, DeeplyNestedExprAndStmtTreeReloads) {
  constexpr uint32_t kDepth = 400u;

  svpp::ir::SimDesign design;
  svpp::ir::SimScope sc;
  sc.id = ScopeId(0);
  sc.name = "top";
  sc.full_path = "top";
  sc.module_name = "top";
  sc.signals.push_back(SignalId(0));
  design.scopes.push_back(std::move(sc));

  svpp::ir::SimSignal sig;
  sig.id = SignalId(0);
  sig.scope = ScopeId(0);
  sig.name = "x";
  sig.full_path = "top.x";
  sig.width = 32u;
  sig.msb = 31;
  sig.init_val = Logic4::FromU64(32u, 1u, false);
  design.signals.push_back(std::move(sig));

  // Build depth-400 nested UnaryIrExpr chain wrapping a ConstExpr.
  auto expr = std::make_unique<svpp::ir::IrExpr>();
  expr->cached_width = 32u;
  expr->node = svpp::ir::ConstExpr{.value = Logic4::FromU64(32u, 42u, false)};
  for (uint32_t i = 0; i < kDepth; ++i) {
    auto wrap = std::make_unique<svpp::ir::IrExpr>();
    wrap->cached_width = 32u;
    wrap->node = svpp::ir::UnaryIrExpr{.op = svpp::ir::IrUnaryOp::kBitNot, .operand = std::move(expr)};
    expr = std::move(wrap);
  }

  // Build depth-400 nested BlockIrStmt chain wrapping an AssignIrStmt.
  auto leaf = std::make_unique<svpp::ir::IrStmt>();
  svpp::ir::IrLvalue lv;
  lv.width = 32u;
  lv.four_state = true;
  lv.target = svpp::ir::SignalLval{.signal = SignalId(0)};
  leaf->node = svpp::ir::AssignIrStmt{
      .non_blocking = false,
      .lhs = std::move(lv),
      .rhs = std::move(expr),
  };
  svpp::ir::IrStmtPtr stmt = std::move(leaf);
  for (uint32_t i = 0; i < kDepth; ++i) {
    auto blk = std::make_unique<svpp::ir::IrStmt>();
    svpp::ir::BlockIrStmt b;
    b.stmts.push_back(std::move(stmt));
    blk->node = std::move(b);
    stmt = std::move(blk);
  }

  svpp::ir::SimProcess proc;
  proc.id = ProcessId(0);
  proc.scope = ScopeId(0);
  proc.kind = svpp::ir::SimProcessKind::kInitial;
  proc.body = std::move(stmt);
  proc.write_signals.push_back(SignalId(0));
  design.processes.push_back(std::move(proc));
  design.RebuildPathIndices();

  ScopedTempDir tmp("deep_tree");
  const auto cache_path = tmp.dir / "deep.ircache";
  const std::string fp = "deep_tree_400_fp";
  auto saved = SaveSimDesignCache(design, cache_path, fp);
  ASSERT_TRUE(saved.has_value()) << saved.error().Format();

  auto loaded = LoadSimDesignCache(cache_path, fp);
  ASSERT_TRUE(loaded.has_value()) << loaded.error().Format();
  ASSERT_EQ(loaded->processes.size(), 1u);

  // Unwrap depth-400 BlockIrStmt chain and verify leaf AssignIrStmt + depth-400 UnaryIrExpr chain.
  const svpp::ir::IrStmt* cur_s = loaded->processes[0].body.get();
  for (uint32_t i = 0; i < kDepth; ++i) {
    ASSERT_NE(cur_s, nullptr);
    const auto* blk = std::get_if<svpp::ir::BlockIrStmt>(&cur_s->node);
    ASSERT_NE(blk, nullptr);
    ASSERT_EQ(blk->stmts.size(), 1u);
    cur_s = blk->stmts[0].get();
  }
  const auto* asn = std::get_if<svpp::ir::AssignIrStmt>(&cur_s->node);
  ASSERT_NE(asn, nullptr);
  const svpp::ir::IrExpr* cur_e = asn->rhs.get();
  for (uint32_t i = 0; i < kDepth; ++i) {
    ASSERT_NE(cur_e, nullptr);
    const auto* un = std::get_if<svpp::ir::UnaryIrExpr>(&cur_e->node);
    ASSERT_NE(un, nullptr);
    cur_e = un->operand.get();
  }
  const auto* lit = std::get_if<svpp::ir::ConstExpr>(&cur_e->node);
  ASSERT_NE(lit, nullptr);
  EXPECT_EQ(lit->value.ToU64(), std::optional<uint64_t>(42u));
}

// =============================================================================
// 6. Malformed / Truncated / OOB / OOM-Bomb `.ircache` Rejection Tests
// =============================================================================

TEST(SvppIrCacheGlsGateSwitchTest, RejectsHugeElementCountWithoutOomAndRejectsOobGlsGateSwitch) {
  ScopedTempDir tmp("corrupt");

  // (a) Huge count (30,000,000 <= kMaxCacheElements=32M) in a tiny buffer must reject cleanly.
  {
    std::vector<uint8_t> payload;
    PushU32(payload, static_cast<uint32_t>(-9));
    PushU32(payload, static_cast<uint32_t>(-9));
    PushU32(payload, 30'000'000u);  // files count with 0 remaining bytes!
    const auto p = tmp.dir / "oom_bomb.ircache";
    WriteCraftedV17Cache(p, "oom_fp", payload);
    auto res = LoadSimDesignCache(p, "oom_fp");
    ASSERT_FALSE(res.has_value());
    EXPECT_EQ(res.error().code, ErrorCode::kIo);
  }

  // (b) Truncated `.ircache` file after valid save must fail cleanly.
  auto make_base_design = []() {
    svpp::ir::SimDesign d;
    svpp::ir::SimScope sc;
    sc.id = ScopeId(0);
    sc.name = "t";
    sc.full_path = "t";
    sc.module_name = "t";
    d.scopes.push_back(std::move(sc));
    svpp::ir::SimSignal sig;
    sig.id = SignalId(0);
    sig.scope = ScopeId(0);
    sig.name = "w";
    sig.full_path = "t.w";
    sig.width = 4u;
    sig.msb = 3;
    sig.net_kind = NetKind::kWire;
    sig.init_val = Logic4::AllZ(4u);
    d.signals.push_back(std::move(sig));
    svpp::ir::SimNet net;
    net.id = NetId(0);
    net.signal = SignalId(0);
    net.width = 4u;
    net.drivers.push_back(svpp::ir::NetDriverSlot{.id = DriverId(0), .bit_lsb = 0, .width = 4});
    d.nets.push_back(std::move(net));
    d.RebuildPathIndices();
    return d;
  };

  auto expect_reload_rejected = [&](const svpp::ir::SimDesign& bad_design, std::string_view tag) {
    const auto p = tmp.dir / (std::string(tag) + ".ircache");
    auto saved = SaveSimDesignCache(bad_design, p, tag);
    ASSERT_TRUE(saved.has_value()) << tag << ": " << saved.error().Format();
    auto loaded = LoadSimDesignCache(p, tag);
    ASSERT_FALSE(loaded.has_value()) << "expected LoadSimDesignCache rejection for: " << tag;
    EXPECT_EQ(loaded.error().code, ErrorCode::kIo) << tag;
  };

  // (c) OOB `udp_def_idx` in `gls.udp_instances`.
  {
    auto d = make_base_design();
    d.gls.udp_instances.push_back(svpp::ir::UdpInstanceIR{.udp_def_idx = 5u});
    expect_reload_rejected(d, "oob_udp_def_idx");
  }
  // (d) OOB index in `gls.udp_def_by_name`.
  {
    auto d = make_base_design();
    d.gls.udp_def_by_name.emplace("ghost_udp", 3u);
    expect_reload_rejected(d, "oob_udp_def_by_name");
  }
  // (e) OOB signal in `gls.specify_paths`.
  {
    auto d = make_base_design();
    d.gls.specify_paths.push_back(svpp::ir::SpecifyPathIR{.src_sig = SignalId(99)});
    expect_reload_rejected(d, "oob_specify_sig");
  }
  // (f) Template-tagged signal in `gls.timing_checks`.
  {
    auto d = make_base_design();
    d.gls.timing_checks.push_back(
        svpp::ir::TimingCheckIR{.notifier_sig = svpp::ir::MakeTemplateSignalSlot(0u)});
    expect_reload_rejected(d, "tmpl_sig_tchk");
  }
  // (g) Non-finite scale in `gls.specify_paths`.
  {
    auto d = make_base_design();
    d.gls.specify_paths.push_back(
        svpp::ir::SpecifyPathIR{.unit_to_precision_scale = std::numeric_limits<double>::quiet_NaN()});
    expect_reload_rejected(d, "nan_specify_scale");
  }
  // (h) OOB `SignalBitRef` slice (`lsb + width > signal.width`) in `gate_switch.switches`.
  {
    auto d = make_base_design();
    svpp::ir::SwitchPrimitiveIR sw;
    sw.term_a = svpp::ir::SignalBitRef{.signal = SignalId(0), .net = NetId(0), .lsb = 2u, .width = 4u};
    d.gate_switch.switches.push_back(std::move(sw));
    expect_reload_rejected(d, "oob_switch_slice");
  }
  // (i) OOB driver slot in `gate_switch.pulls`.
  {
    auto d = make_base_design();
    svpp::ir::PullPrimitiveIR pull;
    pull.target = svpp::ir::SignalBitRef{.signal = SignalId(0), .net = NetId(0), .lsb = 0u, .width = 1u};
    pull.driver = DriverId(7);
    d.gate_switch.pulls.push_back(std::move(pull));
    expect_reload_rejected(d, "oob_pull_driver");
  }
  // (j) OOB index in `gate_switch.net_meta_by_net` and `driver_meta_by_proc`.
  {
    auto d = make_base_design();
    d.gate_switch.net_meta_by_net.emplace(0u, 99u);
    expect_reload_rejected(d, "oob_net_meta_map");
  }
  {
    auto d = make_base_design();
    d.gate_switch.driver_meta_by_proc.emplace(42u, 0u);
    expect_reload_rejected(d, "oob_driver_proc_map");
  }
  // (k) Corrupt `UdpSymbol` mask bits (high bits outside 0x7).
  {
    auto d = make_base_design();
    svpp::ir::UdpDefIR def;
    def.name = "bad_sym";
    svpp::ir::UdpTableRowIR row;
    row.next_state.level_mask = 0x80u;
    def.rows.push_back(std::move(row));
    d.gls.udp_defs.push_back(std::move(def));
    expect_reload_rejected(d, "bad_udp_mask");
  }
  // (l) Truncated file fails cleanly.
  {
    auto d = make_base_design();
    const auto full_p = tmp.dir / "full.ircache";
    const auto trunc_p = tmp.dir / "trunc.ircache";
    ASSERT_TRUE(SaveSimDesignCache(d, full_p, "trunc_fp").has_value());
    std::ifstream ifs(full_p, std::ios::binary);
    std::vector<uint8_t> bytes((std::istreambuf_iterator<char>(ifs)),
                               std::istreambuf_iterator<char>());
    ASSERT_GT(bytes.size(), 64u);
    bytes.resize(bytes.size() - 5u);
    std::ofstream ofs(trunc_p, std::ios::binary | std::ios::trunc);
    ofs.write(reinterpret_cast<const char*>(bytes.data()),
              static_cast<std::streamsize>(bytes.size()));
    ofs.close();
    auto res = LoadSimDesignCache(trunc_p, "trunc_fp");
    ASSERT_FALSE(res.has_value());
    EXPECT_EQ(res.error().code, ErrorCode::kIo);
  }
}

// =============================================================================
// 7. Save-Error Reporting on Invalid / Non-Writable Path
// =============================================================================

TEST(SvppIrCacheGlsGateSwitchTest, SaveErrorSurfacesActionableIoDiagnostic) {
  ScopedTempDir tmp("save_err");
  const auto blocker = tmp.dir / "regular_file_not_dir";
  {
    std::ofstream ofs(blocker, std::ios::binary | std::ios::trunc);
    ASSERT_TRUE(ofs.is_open());
    ofs << "not a directory";
  }
  const auto invalid_cache_path = blocker / "nested.ircache";

  svpp::ir::SimDesign empty_design;
  auto res = SaveSimDesignCache(empty_design, invalid_cache_path, "save_err_fp");
  ASSERT_FALSE(res.has_value());
  EXPECT_EQ(res.error().code, ErrorCode::kIo);
  EXPECT_FALSE(res.error().message.empty());
  EXPECT_NE(res.error().message.find(blocker.filename().string()), std::string::npos)
      << res.error().message;
}

// =============================================================================
// 8. Schema v18: EventWaitIrStmt::array_events & Local/Signal unpacked_dims
// =============================================================================

TEST(SvppIrCacheGlsGateSwitchTest, SchemaV18ArrayEventsAndUnpackedDimsRoundTrip) {
  svpp::ir::SimDesign orig;
  svpp::ir::SimScope sc;
  sc.id = svpp::ScopeId(0u);
  sc.name = "top";
  sc.full_path = "top";
  orig.scopes.push_back(sc);

  svpp::ir::SimSignal sig;
  sig.id = svpp::SignalId(0u);
  sig.scope = svpp::ScopeId(0u);
  sig.name = "mat";
  sig.full_path = "top.mat";
  sig.width = 64u;
  sig.hvl_kind = svpp::ir::HvlKind::kAssocArray;
  sig.hvl_elem_is_string = true;
  sig.init_val = Logic4::Zero(64, false);
  orig.signals.push_back(sig);

  svpp::ir::SimArray arr;
  arr.id = svpp::ArrayId(0u);
  arr.scope = svpp::ScopeId(0u);
  arr.name = "mem";
  arr.full_path = "top.mem";
  arr.elem_width = 8u;
  arr.total_elems = 4u;
  arr.elem_init = Logic4::Zero(8, false);
  arr.dims.push_back(svpp::ir::ArrayDimInfo{.left = 0, .right = 3, .count = 4u});
  orig.arrays.push_back(arr);

  const svpp::ir::ClassFieldDim assoc_dim{
      .kind = svpp::ir::HvlKind::kAssocArray,
      .fixed_size = 0u,
      .fixed_lo = 0,
      .fixed_descending = false,
      .queue_capacity = 0u,
      .key_is_string = false,
      .key_width = 32u,
      .key_signed = true,
      .key_class_id = svpp::ClassId::Invalid(),
      .key_enum_id = 3u,
  };
  const svpp::ir::ClassFieldDim fixed_dim{
      .kind = svpp::ir::HvlKind::kDynArray,
      .fixed_size = 3u,
      .fixed_lo = 1,
      .fixed_descending = true,
      .queue_capacity = 0u,
      .key_is_string = false,
      .key_width = 0u,
      .key_signed = true,
      .key_class_id = svpp::ClassId::Invalid(),
      .key_enum_id = std::nullopt,
  };
  const svpp::ir::ClassFieldDim queue_dim{
      .kind = svpp::ir::HvlKind::kQueue,
      .fixed_size = 0u,
      .fixed_lo = 0,
      .fixed_descending = false,
      .queue_capacity = 5u,
      .key_is_string = false,
      .key_width = 0u,
      .key_signed = true,
      .key_class_id = svpp::ClassId::Invalid(),
      .key_enum_id = std::nullopt,
  };
  orig.signal_unpacked_dims.emplace(0u, std::vector<svpp::ir::ClassFieldDim>{assoc_dim, fixed_dim});

  svpp::ir::SimProcess proc;
  proc.id = svpp::ProcessId(0u);
  proc.scope = svpp::ScopeId(0u);
  proc.kind = svpp::ir::SimProcessKind::kAlways;
  svpp::ir::LocalSlotMeta lm;
  lm.name = "loc_q";
  lm.width = 64u;
  lm.hvl_kind = svpp::ir::HvlKind::kQueue;
  lm.hvl_elem_is_string = true;
  lm.unpacked_dims = {queue_dim, fixed_dim};
  proc.locals.push_back(lm);
  svpp::ir::EventWaitIrStmt ew;
  ew.array_events = {svpp::ArrayId(0u)};
  ew.body = std::make_unique<svpp::ir::IrStmt>(svpp::ir::IrStmt{.node = svpp::ir::NopStmt{}});
  proc.body = std::make_unique<svpp::ir::IrStmt>(svpp::ir::IrStmt{.node = std::move(ew)});
  orig.processes.push_back(std::move(proc));

  ScopedTempDir tmp("v18_rt");
  const auto p1 = tmp.dir / "v18_a.ircache";
  const auto p2 = tmp.dir / "v18_b.ircache";
  const std::string fp = "v18_struct_fp";

  auto s1 = SaveSimDesignCache(orig, p1, fp);
  ASSERT_TRUE(s1.has_value()) << s1.error().Format();
  EXPECT_EQ(s1->schema_version, 19u);

  IrCacheMetadata meta;
  auto loaded = LoadSimDesignCache(p1, fp, &meta);
  ASSERT_TRUE(loaded.has_value()) << loaded.error().Format();
  EXPECT_EQ(meta.schema_version, 19u);

  // Verify `EventWaitIrStmt::array_events` survived losslessly.
  ASSERT_EQ(loaded->processes.size(), 1u);
  ASSERT_NE(loaded->processes[0].body, nullptr);
  const auto* lew = std::get_if<svpp::ir::EventWaitIrStmt>(&loaded->processes[0].body->node);
  ASSERT_NE(lew, nullptr);
  ASSERT_EQ(lew->array_events.size(), 1u);
  EXPECT_EQ(lew->array_events[0], svpp::ArrayId(0u));

  // Verify `LocalSlotMeta::unpacked_dims` survived losslessly.
  ASSERT_EQ(loaded->processes[0].locals.size(), 1u);
  const auto& ldims = loaded->processes[0].locals[0].unpacked_dims;
  ASSERT_EQ(ldims.size(), 2u);
  EXPECT_EQ(ldims[0].kind, svpp::ir::HvlKind::kQueue);
  EXPECT_EQ(ldims[0].queue_capacity, 5u);
  EXPECT_EQ(ldims[1].kind, svpp::ir::HvlKind::kDynArray);
  EXPECT_EQ(ldims[1].fixed_size, 3u);
  EXPECT_EQ(ldims[1].fixed_lo, 1);
  EXPECT_TRUE(ldims[1].fixed_descending);

  // Verify `SimDesign::signal_unpacked_dims` survived losslessly.
  const auto sdit = loaded->signal_unpacked_dims.find(0u);
  ASSERT_NE(sdit, loaded->signal_unpacked_dims.end());
  ASSERT_EQ(sdit->second.size(), 2u);
  EXPECT_EQ(sdit->second[0].kind, svpp::ir::HvlKind::kAssocArray);
  EXPECT_EQ(sdit->second[0].key_width, 32u);
  EXPECT_TRUE(sdit->second[0].key_signed);
  EXPECT_EQ(sdit->second[0].key_enum_id, std::optional<uint32_t>(3u));
  EXPECT_EQ(sdit->second[1].fixed_size, 3u);
  EXPECT_EQ(sdit->second[1].fixed_lo, 1);
  EXPECT_TRUE(sdit->second[1].fixed_descending);

  // Deterministic re-save SHA-256 identity.
  auto s2 = SaveSimDesignCache(*loaded, p2, fp);
  ASSERT_TRUE(s2.has_value()) << s2.error().Format();
  EXPECT_EQ(s2->content_sha256, s1->content_sha256);

  // Negative validation: OOB `array_events` and OOB `signal_unpacked_dims` are rejected.
  {
    auto bad = LoadSimDesignCache(p1, fp);
    ASSERT_TRUE(bad.has_value());
    std::get<svpp::ir::EventWaitIrStmt>(bad->processes[0].body->node)
        .array_events.push_back(svpp::ArrayId(99u));
    const auto bad_p = tmp.dir / "v18_oob_arr.ircache";
    ASSERT_TRUE(SaveSimDesignCache(*bad, bad_p, "bad_arr").has_value());
    auto res = LoadSimDesignCache(bad_p, "bad_arr");
    ASSERT_FALSE(res.has_value());
    EXPECT_EQ(res.error().code, ErrorCode::kIo);
  }
  {
    auto bad = LoadSimDesignCache(p1, fp);
    ASSERT_TRUE(bad.has_value());
    bad->signal_unpacked_dims.emplace(77u, std::vector<svpp::ir::ClassFieldDim>{fixed_dim});
    const auto bad_p = tmp.dir / "v18_oob_sud.ircache";
    ASSERT_TRUE(SaveSimDesignCache(*bad, bad_p, "bad_sud").has_value());
    auto res = LoadSimDesignCache(bad_p, "bad_sud");
    ASSERT_FALSE(res.has_value());
    EXPECT_EQ(res.error().code, ErrorCode::kIo);
  }
}

TEST(SvppIrCacheGlsGateSwitchTest, SchemaV18AlwaysStarArrayAndMixedHvlSimEquivalence) {
  constexpr std::string_view kSv = R"sv(
`timescale 1ns/1ns
module top;
  logic [7:0] mem [0:3];
  logic [7:0] sum;
  string sig_s2d [0:1][];
  string sig_m [int][0:2];

  always @(*) begin
    sum = mem[0] + mem[1] + mem[2] + mem[3];
  end

  initial begin
    string loc_s2d [0:1][];
    string loc_m [int][0:2];
    logic [7:0] loc_d [][0:1];
    string dyn2d [][];

    mem[0] = 8'd10;
    mem[1] = 8'd20;
    mem[2] = 8'd30;
    mem[3] = 8'd40;
    #1 $display("SUM0=%0d", sum);
    mem[2] = 8'd35;
    #1 $display("SUM1=%0d", sum);
    mem[0] <= 8'd15;
    #1 $display("SUM2=%0d", sum);

    sig_s2d[0] = new[2];
    sig_s2d[0][0] = "alpha";
    sig_s2d[0][1] = "beta";
    sig_m[5][2] = "gamma";

    loc_s2d[1] = new[2];
    loc_s2d[1][0] = "delta";
    loc_s2d[1][1] = "eps";
    loc_m[7][1] = "zeta";
    loc_d = new[2];
    loc_d[0][1] = 8'hA5;
    loc_d[1][0] = 8'h3C;

    dyn2d = new[1];
    dyn2d[0] = new[2];
    dyn2d[0][0] = "hi";
    dyn2d[0][1] = "sv";

    $display("SIG=%s,%s,%s", sig_s2d[0][0], sig_s2d[0][1], sig_m[5][2]);
    $display("LOC=%s,%s,%s,%h,%h", loc_s2d[1][0], loc_s2d[1][1], loc_m[7][1], loc_d[0][1],
             loc_d[1][0]);
    $display("DYN=%s,%s", dyn2d[0][0], dyn2d[0][1]);
    $finish;
  end
endmodule
)sv";

  auto compiled = svpp::frontend::CompileString("v18_sim.sv", std::string(kSv));
  ASSERT_TRUE(compiled.has_value()) << compiled.error().Format();
  const svpp::ir::SimDesign& orig = *compiled;

  ScopedTempDir tmp("v18_sim");
  const auto p1 = tmp.dir / "v18_sim1.ircache";
  const auto p2 = tmp.dir / "v18_sim2.ircache";
  const std::string fp = ComputeSha256Hex(kSv);

  auto s1 = SaveSimDesignCache(orig, p1, fp);
  ASSERT_TRUE(s1.has_value()) << s1.error().Format();
  EXPECT_EQ(s1->schema_version, 19u);

  auto loaded = LoadSimDesignCache(p1, fp);
  ASSERT_TRUE(loaded.has_value()) << loaded.error().Format();

  auto s2 = SaveSimDesignCache(*loaded, p2, fp);
  ASSERT_TRUE(s2.has_value()) << s2.error().Format();
  EXPECT_EQ(s2->content_sha256, s1->content_sha256);

  const SimOutcome ref_out = RunDesign(orig);
  const SimOutcome cache_out = RunDesign(*loaded);
  EXPECT_EQ(cache_out.stdout_text, ref_out.stdout_text);
  EXPECT_EQ(cache_out.sim_time, ref_out.sim_time);
  EXPECT_NE(ref_out.stdout_text.find("SUM0=100"), std::string::npos) << ref_out.stdout_text;
  EXPECT_NE(ref_out.stdout_text.find("SUM1=105"), std::string::npos) << ref_out.stdout_text;
  EXPECT_NE(ref_out.stdout_text.find("SUM2=110"), std::string::npos) << ref_out.stdout_text;
  EXPECT_NE(ref_out.stdout_text.find("SIG=alpha,beta,gamma"), std::string::npos)
      << ref_out.stdout_text;
  EXPECT_NE(ref_out.stdout_text.find("LOC=delta,eps,zeta,a5,3c"), std::string::npos)
      << ref_out.stdout_text;
  EXPECT_NE(ref_out.stdout_text.find("DYN=hi,sv"), std::string::npos) << ref_out.stdout_text;
}

// =============================================================================
// 9. Schema v19: HvlNewIrExpr::elem_four_state Codec & Stale v18 Rejection
// =============================================================================

TEST(SvppIrCacheGlsGateSwitchTest, SchemaV19HvlNewElemFourStateCodecAndRejectsV18) {
  static_assert(kIrCacheSchemaVersion == 19u);
  EXPECT_EQ(kIrCacheSchemaVersion, 19u);

  constexpr std::string_view kSv = R"sv(
`timescale 1ns/1ns
module top;
  typedef struct packed {
    bit [7:0] a;
    int       b;
  } s2_t;

  typedef struct packed {
    logic [7:0] a;
    bit [7:0]   b;
  } s4_t;

  class holder_c;
    s2_t c_d2[];
    s4_t c_d4[];
    function new();
      c_d2 = new[2];
      c_d4 = new[2];
    endfunction
  endclass

  s2_t        d2_struct[];
  int         d2_int[];
  logic [7:0] d4_logic[];
  s4_t        d4_struct[];
  s2_t        d2_mat[][];
  s4_t        d4_mat[][];
  holder_c    h;

  initial begin
    d2_struct = new[3];
    d2_struct = new[4](d2_struct);
    d2_int = new[2];
    d4_logic = new[3];
    d4_struct = new[3];
    d4_struct = new[4](d4_struct);
    d2_mat = new[1];
    d2_mat[0] = new[2];
    d4_mat = new[1];
    d4_mat[0] = new[2];
    h = new();
    $display("SZ=%0d,%0d,%0d,%0d", d2_struct.size(), d4_logic.size(), d4_struct.size(),
             h.c_d2.size());
    $finish;
  end
endmodule
)sv";

  auto compiled = svpp::frontend::CompileString("v19_hvl_new.sv", std::string(kSv));
  ASSERT_TRUE(compiled.has_value()) << compiled.error().Format();
  const svpp::ir::SimDesign& orig = *compiled;

  struct DynNewSummary {
    std::string label;
    uint32_t elem_width = 0u;
    bool elem_signed = false;
    bool elem_four_state = false;
    bool elem_is_handle = false;
    bool operator==(const DynNewSummary&) const = default;
  };

  auto collect_dyn_news = [](const svpp::ir::SimDesign& d) {
    std::vector<DynNewSummary> out;
    auto visit_stmt = [&](auto&& self, const svpp::ir::IrStmt* st) -> void {
      if (st == nullptr) {
        return;
      }
      if (const auto* blk = std::get_if<svpp::ir::BlockIrStmt>(&st->node)) {
        for (const auto& s : blk->stmts) {
          self(self, s.get());
        }
      } else if (const auto* asn = std::get_if<svpp::ir::AssignIrStmt>(&st->node)) {
        if (asn->rhs != nullptr) {
          if (const auto* hn = svpp::ir::GetBoxedIf<svpp::ir::HvlNewIrExpr>(asn->rhs->node);
              hn != nullptr && hn->kind == svpp::ir::HvlKind::kDynArray) {
            std::string lbl = hn->inst_name;
            if (lbl.empty()) {
              if (const auto* hil = svpp::ir::GetBoxedIf<svpp::ir::HvlIndexLval>(asn->lhs.target);
                  hil != nullptr && hil->handle_sig.IsValid() &&
                  hil->handle_sig.Index() < d.signals.size()) {
                lbl = d.signals[hil->handle_sig.Index()].full_path + "[]";
              }
            }
            out.push_back(DynNewSummary{
                .label = std::move(lbl),
                .elem_width = hn->elem_width,
                .elem_signed = hn->elem_signed,
                .elem_four_state = hn->elem_four_state,
                .elem_is_handle = hn->elem_is_handle,
            });
          }
        }
      } else if (const auto* ifs = std::get_if<svpp::ir::IfIrStmt>(&st->node)) {
        self(self, ifs->then_branch.get());
        self(self, ifs->else_branch.get());
      } else if (const auto* fr = std::get_if<svpp::ir::ForIrStmt>(&st->node)) {
        self(self, fr->body.get());
      } else if (const auto* wh = std::get_if<svpp::ir::WhileIrStmt>(&st->node)) {
        self(self, wh->body.get());
      }
    };
    for (const auto& p : d.processes) {
      visit_stmt(visit_stmt, p.body.get());
    }
    for (const auto& sp : d.subprograms) {
      for (const auto& st : sp.body) {
        visit_stmt(visit_stmt, st.get());
      }
    }
    return out;
  };

  const auto orig_news = collect_dyn_news(orig);
  ASSERT_GE(orig_news.size(), 11u);

  auto expect_flag = [&](std::string_view label, bool want_four_state, bool want_handle = false) {
    size_t hits = 0u;
    for (const auto& item : orig_news) {
      if (item.label == label) {
        ++hits;
        EXPECT_EQ(item.elem_four_state, want_four_state) << label;
        EXPECT_EQ(item.elem_is_handle, want_handle) << label;
      }
    }
    EXPECT_GT(hits, 0u) << "missing HvlNewIrExpr for " << label;
  };

  expect_flag("top.d2_struct", false);
  expect_flag("top.d2_int", false);
  expect_flag("top.d4_logic", true);
  expect_flag("top.d4_struct", true);
  expect_flag("top.d2_mat", false, true);
  expect_flag("top.d2_mat[]", false);
  expect_flag("top.d4_mat", false, true);
  expect_flag("top.d4_mat[]", true);
  expect_flag("c_d2", false);
  expect_flag("c_d4", true);

  ScopedTempDir tmp("v19_hvl_new");
  const auto p1 = tmp.dir / "v19_a.ircache";
  const auto p2 = tmp.dir / "v19_b.ircache";
  const std::string fp = ComputeSha256Hex(kSv);

  auto s1 = SaveSimDesignCache(orig, p1, fp);
  ASSERT_TRUE(s1.has_value()) << s1.error().Format();
  EXPECT_EQ(s1->schema_version, 19u);

  IrCacheMetadata meta;
  auto loaded = LoadSimDesignCache(p1, fp, &meta);
  ASSERT_TRUE(loaded.has_value()) << loaded.error().Format();
  EXPECT_EQ(meta.schema_version, 19u);

  const auto loaded_news = collect_dyn_news(*loaded);
  EXPECT_EQ(loaded_news, orig_news);

  auto s2 = SaveSimDesignCache(*loaded, p2, fp);
  ASSERT_TRUE(s2.has_value()) << s2.error().Format();
  EXPECT_EQ(s2->content_sha256, s1->content_sha256);

  EXPECT_EQ(RunDesign(*loaded).stdout_text, RunDesign(orig).stdout_text);

  // Stale v18 header must be rejected cleanly with ErrorCode::kIo.
  {
    constexpr uint32_t kStaleV18Schema = 18u;
    const std::string stale_fp = "stale_v18_fp";
    const std::vector<uint8_t> empty_payload;
    std::vector<uint8_t> digest_in;
    PushU32(digest_in, kStaleV18Schema);
    PushU64(digest_in, kIrCacheLayoutFingerprint);
    PushStr(digest_in, stale_fp);
    const std::string hex = ComputeSha256Hex(digest_in);
    ASSERT_EQ(hex.size(), 64u);
    auto nibble = [](char c) -> uint8_t {
      return (c >= '0' && c <= '9') ? static_cast<uint8_t>(c - '0')
                                    : static_cast<uint8_t>(10 + (c - 'a'));
    };
    std::array<uint8_t, 32> digest{};
    for (size_t i = 0; i < 32u; ++i) {
      digest[i] = static_cast<uint8_t>((nibble(hex[i * 2u]) << 4u) | nibble(hex[i * 2u + 1u]));
    }
    std::vector<uint8_t> raw = {'S', 'V', 'I', 'R', 0x02, 0x00, 0x00, 0x00};
    PushU32(raw, kStaleV18Schema);
    PushU64(raw, static_cast<uint64_t>(empty_payload.size()));
    raw.insert(raw.end(), digest.begin(), digest.end());
    PushStr(raw, stale_fp);

    const auto stale_p = tmp.dir / "stale_v18.ircache";
    std::ofstream ofs(stale_p, std::ios::binary | std::ios::trunc);
    ASSERT_TRUE(ofs.is_open());
    ofs.write(reinterpret_cast<const char*>(raw.data()), static_cast<std::streamsize>(raw.size()));
    ofs.close();

    auto stale_res = LoadSimDesignCache(stale_p, stale_fp);
    ASSERT_FALSE(stale_res.has_value());
    EXPECT_EQ(stale_res.error().code, ErrorCode::kIo);
  }
}

}  // namespace
