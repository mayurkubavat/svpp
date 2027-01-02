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
#include "svpp/cache/cas_store.hpp"
#include "svpp/frontend/lower.hpp"
#include "svpp/ir/design.hpp"
#include "svpp/ir/ir_pack_generated.h"
#include "svpp/ir/relocate.hpp"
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
using svpp::sim::DeserializeSimDesignFromBuffer;
using svpp::sim::IrCacheMetadata;
using svpp::sim::kIrCacheLayoutFingerprint;
using svpp::sim::kIrCacheSchemaVersion;
using svpp::sim::LoadSimDesignCache;
using svpp::sim::SaveSimDesignCache;
using svpp::sim::SerializeSimDesignToBuffer;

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

std::vector<uint8_t> WrapSvpkEnvelope(std::span<const uint8_t> payload) {
  std::vector<uint8_t> raw;
  raw.reserve(svpp::ir::kIrPackEnvelopeBytes + payload.size());
  raw.insert(raw.end(), svpp::ir::kIrPackEnvelopeMagic.begin(),
             svpp::ir::kIrPackEnvelopeMagic.end());
  PushU64(raw, static_cast<uint64_t>(payload.size()));
  const auto digest = svpp::cache::Blake3Stream::HashBytes(payload);
  raw.insert(raw.end(), digest.bytes.begin(), digest.bytes.end());
  raw.insert(raw.end(), payload.begin(), payload.end());
  return raw;
}

void WriteCraftedSvpkCache(const std::filesystem::path& path, std::span<const uint8_t> payload) {
  const auto raw = WrapSvpkEnvelope(payload);
  std::ofstream ofs(path, std::ios::binary | std::ios::trunc);
  ASSERT_TRUE(ofs.is_open());
  ofs.write(reinterpret_cast<const char*>(raw.data()), static_cast<std::streamsize>(raw.size()));
  ASSERT_TRUE(ofs.good());
}

void WriteCraftedLegacySvirCache(const std::filesystem::path& path, uint32_t schema_ver,
                                 std::string_view fp, const std::vector<uint8_t>& payload) {
  std::vector<uint8_t> digest_in;
  PushU32(digest_in, schema_ver);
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
  PushU32(raw, schema_ver);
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
  EXPECT_EQ(s1->schema_version, kIrCacheSchemaVersion);
  EXPECT_EQ(s1->schema_version, kIrCacheSchemaVersion);

  IrCacheMetadata meta;
  auto loaded = LoadSimDesignCache(p1, fp, &meta);
  ASSERT_TRUE(loaded.has_value()) << loaded.error().Format();
  EXPECT_EQ(meta.schema_version, kIrCacheSchemaVersion);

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
  const Logic4 wide_val =
      Logic4::FromPlanesSpan(kWideBits, /*is_signed=*/true, val_words, xz_words);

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
    wrap->node =
        svpp::ir::UnaryIrExpr{.op = svpp::ir::IrUnaryOp::kBitNot, .operand = std::move(expr)};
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

  // (a) Huge vector count (30,000,000 <= kMaxCacheElements=32M) and oversized Logic4 count in a
  //     tiny SVPK FlatBuffers payload must reject cleanly without OOM.
  {
    flatbuffers::FlatBufferBuilder fbb(256);
    const auto fp_off = fbb.CreateString("oom_fp");
    const auto hdr = svpp::ir_pack::CreateIrPackHeader(fbb, svpp::ir::kIrPackContainerVersion,
                                                       kIrCacheSchemaVersion,
                                                       kIrCacheLayoutFingerprint, fp_off, -9, -9);
    const std::vector<uint8_t> sp_blob = {'a'};
    const std::vector<uint32_t> sp_offs = {0u, 0u, 1u};
    const auto sp = svpp::ir_pack::CreateStringPoolSection(fbb, fbb.CreateVector(sp_blob),
                                                           fbb.CreateVector(sp_offs));
    const std::vector<svpp::ir_pack::SourceFileFb> files_vec = {
        svpp::ir_pack::SourceFileFb(0x13572468u, 1u, 0u, 0u, 0u),
    };
    const auto files = svpp::ir_pack::CreateFilesSection(fbb, fbb.CreateVectorOfStructs(files_vec));
    const auto root = svpp::ir_pack::CreateIrPack(fbb, hdr, sp, 0, 0, files);
    svpp::ir_pack::FinishIrPackBuffer(fbb, root);
    std::vector<uint8_t> payload(fbb.GetBufferPointer(), fbb.GetBufferPointer() + fbb.GetSize());

    // Patch the 1-element `files` vector length word right before the sentinel SourceFileFb id
    // (`0x13572468`) to 30,000,000 and re-sign with valid BLAKE3.
    const std::vector<uint8_t> needle = {0x01u, 0x00u, 0x00u, 0x00u, 0x68u, 0x24u, 0x57u, 0x13u};
    const auto it = std::search(payload.begin(), payload.end(), needle.begin(), needle.end());
    ASSERT_NE(it, payload.end());
    const uint32_t huge_count = 30'000'000u;
    for (uint32_t i = 0; i < 4u; ++i) {
      it[static_cast<std::ptrdiff_t>(i)] = static_cast<uint8_t>((huge_count >> (i * 8u)) & 0xFFu);
    }

    const auto p = tmp.dir / "oom_bomb_vec.ircache";
    WriteCraftedSvpkCache(p, payload);
    auto res = LoadSimDesignCache(p, "oom_fp");
    ASSERT_FALSE(res.has_value());
    EXPECT_EQ(res.error().code, ErrorCode::kIo);
  }
  {
    flatbuffers::FlatBufferBuilder fbb(256);
    const auto fp_off = fbb.CreateString("oom_l4_fp");
    const auto hdr = svpp::ir_pack::CreateIrPackHeader(fbb, svpp::ir::kIrPackContainerVersion,
                                                       kIrCacheSchemaVersion,
                                                       kIrCacheLayoutFingerprint, fp_off, -9, -9);
    const std::vector<uint8_t> sp_blob = {'t', 'p'};
    const std::vector<uint32_t> sp_offs = {0u, 0u, 1u, 2u};
    const auto sp = svpp::ir_pack::CreateStringPoolSection(fbb, fbb.CreateVector(sp_blob),
                                                           fbb.CreateVector(sp_offs));
    const std::vector<svpp::ir_pack::Logic4DescFb> l4_entries = {
        svpp::ir_pack::Logic4DescFb(30'000'000u, 0u, 937'500u, 0u),
    };
    const auto l4 = svpp::ir_pack::CreateLogic4PoolSection(
        fbb, fbb.CreateVector(std::vector<uint32_t>{}), fbb.CreateVectorOfStructs(l4_entries));
    const std::vector<svpp::ir_pack::ScopeRowFb> sc_rows = {
        svpp::ir_pack::ScopeRowFb(0u, 0xFFFF'FFFFu, 1u, 1u, 1u, -9, -9, 0u, 0u, 0u, 0u, 0u, 0u, 0u,
                                  0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 1u, 0u, 0u),
    };
    const std::vector<svpp::ir_pack::StrLogicPairFb> lps = {
        svpp::ir_pack::StrLogicPairFb(2u, 0u),
    };
    const auto scopes =
        svpp::ir_pack::CreateScopesSection(fbb, fbb.CreateVectorOfStructs(sc_rows), 0, 0, 0, 0, 0,
                                           0, 0, fbb.CreateVectorOfStructs(lps), 0);
    const auto root = svpp::ir_pack::CreateIrPack(fbb, hdr, sp, 0, l4, 0, scopes);
    svpp::ir_pack::FinishIrPackBuffer(fbb, root);
    const auto p = tmp.dir / "oom_bomb_l4.ircache";
    WriteCraftedSvpkCache(p, std::span<const uint8_t>(fbb.GetBufferPointer(), fbb.GetSize()));
    auto res = LoadSimDesignCache(p, "oom_l4_fp");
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
    d.gls.specify_paths.push_back(svpp::ir::SpecifyPathIR{
        .unit_to_precision_scale = std::numeric_limits<double>::quiet_NaN()});
    expect_reload_rejected(d, "nan_specify_scale");
  }
  // (h) OOB `SignalBitRef` slice (`lsb + width > signal.width`) in `gate_switch.switches`.
  {
    auto d = make_base_design();
    svpp::ir::SwitchPrimitiveIR sw;
    sw.term_a =
        svpp::ir::SignalBitRef{.signal = SignalId(0), .net = NetId(0), .lsb = 2u, .width = 4u};
    d.gate_switch.switches.push_back(std::move(sw));
    expect_reload_rejected(d, "oob_switch_slice");
  }
  // (i) OOB driver slot in `gate_switch.pulls`.
  {
    auto d = make_base_design();
    svpp::ir::PullPrimitiveIR pull;
    pull.target =
        svpp::ir::SignalBitRef{.signal = SignalId(0), .net = NetId(0), .lsb = 0u, .width = 1u};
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
  EXPECT_EQ(s1->schema_version, kIrCacheSchemaVersion);

  IrCacheMetadata meta;
  auto loaded = LoadSimDesignCache(p1, fp, &meta);
  ASSERT_TRUE(loaded.has_value()) << loaded.error().Format();
  EXPECT_EQ(meta.schema_version, kIrCacheSchemaVersion);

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
  EXPECT_EQ(s1->schema_version, kIrCacheSchemaVersion);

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
  static_assert(kIrCacheSchemaVersion == 20u);
  EXPECT_EQ(kIrCacheSchemaVersion, 20u);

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
  EXPECT_EQ(s1->schema_version, 20u);

  IrCacheMetadata meta;
  auto loaded = LoadSimDesignCache(p1, fp, &meta);
  ASSERT_TRUE(loaded.has_value()) << loaded.error().Format();
  EXPECT_EQ(meta.schema_version, 20u);

  const auto loaded_news = collect_dyn_news(*loaded);
  EXPECT_EQ(loaded_news, orig_news);

  auto s2 = SaveSimDesignCache(*loaded, p2, fp);
  ASSERT_TRUE(s2.has_value()) << s2.error().Format();
  EXPECT_EQ(s2->content_sha256, s1->content_sha256);

  EXPECT_EQ(RunDesign(*loaded).stdout_text, RunDesign(orig).stdout_text);

  // Stale legacy SVIR v18 and v19 headers must be rejected cleanly with ErrorCode::kIo.
  for (uint32_t stale_ver : {18u, 19u}) {
    const std::string stale_fp = "stale_svir_fp";
    const auto stale_p = tmp.dir / ("stale_v" + std::to_string(stale_ver) + ".ircache");
    WriteCraftedLegacySvirCache(stale_p, stale_ver, stale_fp, {});
    auto stale_res = LoadSimDesignCache(stale_p, stale_fp);
    ASSERT_FALSE(stale_res.has_value());
    EXPECT_EQ(stale_res.error().code, ErrorCode::kIo);
  }

  // SVPK container with mismatched schema_version (re-signed with valid BLAKE3) must reject.
  {
    flatbuffers::FlatBufferBuilder fbb(128);
    const auto fp_off = fbb.CreateString("wrong_schema_fp");
    const auto hdr = svpp::ir_pack::CreateIrPackHeader(fbb, svpp::ir::kIrPackContainerVersion,
                                                       kIrCacheSchemaVersion - 1u,
                                                       kIrCacheLayoutFingerprint, fp_off, -9, -9);
    const auto root = svpp::ir_pack::CreateIrPack(fbb, hdr);
    svpp::ir_pack::FinishIrPackBuffer(fbb, root);
    const auto wrong_p = tmp.dir / "wrong_svpk_schema.ircache";
    WriteCraftedSvpkCache(wrong_p, std::span<const uint8_t>(fbb.GetBufferPointer(), fbb.GetSize()));
    auto wrong_res = LoadSimDesignCache(wrong_p, "wrong_schema_fp");
    ASSERT_FALSE(wrong_res.has_value());
    EXPECT_EQ(wrong_res.error().code, ErrorCode::kIo);
  }
}

// =============================================================================
// 8. In-Memory Buffer Serialization Round-Trip & Corruption Rejection
// =============================================================================

TEST(SvppIrCacheGlsGateSwitchTest, SerializeDeserializeSimDesignBufferRoundTrip) {
  constexpr std::string_view kSv = R"sv(
`timescale 1ns/1ps
module buf_rt;
  logic [7:0] a = 8'h12;
  logic [7:0] y;
  assign y = a + 8'h34;
  initial begin
    #1;
    $display("BUF_RT=%02x", y);
    $finish;
  end
endmodule
)sv";

  auto compiled = svpp::frontend::CompileString("buf_rt.sv", std::string(kSv));
  ASSERT_TRUE(compiled.has_value()) << compiled.error().Format();

  auto buf1 = SerializeSimDesignToBuffer(*compiled);
  ASSERT_TRUE(buf1.has_value()) << buf1.error().Format();
  ASSERT_GE(buf1->size(), svpp::ir::kIrPackEnvelopeBytes);
  EXPECT_TRUE(std::equal(svpp::ir::kIrPackEnvelopeMagic.begin(),
                         svpp::ir::kIrPackEnvelopeMagic.end(), buf1->begin()));

  auto restored = DeserializeSimDesignFromBuffer(*buf1);
  ASSERT_TRUE(restored.has_value()) << restored.error().Format();

  auto buf2 = SerializeSimDesignToBuffer(*restored);
  ASSERT_TRUE(buf2.has_value()) << buf2.error().Format();
  EXPECT_EQ(*buf1, *buf2);
  EXPECT_EQ(RunDesign(*restored).stdout_text, RunDesign(*compiled).stdout_text);

  // Truncated envelope (< 48 bytes) must be rejected.
  for (size_t trunc_len : {size_t{4u}, svpp::ir::kIrPackEnvelopeBytes - 1u}) {
    const std::vector<uint8_t> tiny(buf1->begin(),
                                    buf1->begin() + static_cast<std::ptrdiff_t>(trunc_len));
    auto r_tiny = DeserializeSimDesignFromBuffer(tiny);
    ASSERT_FALSE(r_tiny.has_value());
    EXPECT_EQ(r_tiny.error().code, ErrorCode::kIo);
  }

  // Bad magic must be rejected.
  {
    std::vector<uint8_t> bad_magic = *buf1;
    bad_magic[0] ^= 0x01u;
    auto r_magic = DeserializeSimDesignFromBuffer(bad_magic);
    ASSERT_FALSE(r_magic.has_value());
    EXPECT_EQ(r_magic.error().code, ErrorCode::kIo);
  }

  // Corrupted BLAKE3 digest and corrupted payload bit must be rejected.
  {
    std::vector<uint8_t> bad_digest = *buf1;
    bad_digest[16] ^= 0x80u;
    auto r_digest = DeserializeSimDesignFromBuffer(bad_digest);
    ASSERT_FALSE(r_digest.has_value());
    EXPECT_EQ(r_digest.error().code, ErrorCode::kIo);

    std::vector<uint8_t> bad_body = *buf1;
    bad_body[svpp::ir::kIrPackEnvelopeBytes] ^= 0x01u;
    auto r_body = DeserializeSimDesignFromBuffer(bad_body);
    ASSERT_FALSE(r_body.has_value());
    EXPECT_EQ(r_body.error().code, ErrorCode::kIo);
  }

  // Re-signed SVPK with mutated schema_version or layout_fingerprint must be rejected.
  {
    flatbuffers::FlatBufferBuilder fbb_schema(128);
    const auto hdr_s = svpp::ir_pack::CreateIrPackHeader(
        fbb_schema, svpp::ir::kIrPackContainerVersion, kIrCacheSchemaVersion - 1u,
        kIrCacheLayoutFingerprint, fbb_schema.CreateString(""), -9, -9);
    svpp::ir_pack::FinishIrPackBuffer(fbb_schema, svpp::ir_pack::CreateIrPack(fbb_schema, hdr_s));
    const auto bad_schema = WrapSvpkEnvelope(
        std::span<const uint8_t>(fbb_schema.GetBufferPointer(), fbb_schema.GetSize()));
    auto r_schema = DeserializeSimDesignFromBuffer(bad_schema);
    ASSERT_FALSE(r_schema.has_value());
    EXPECT_EQ(r_schema.error().code, ErrorCode::kIo);

    flatbuffers::FlatBufferBuilder fbb_fp(128);
    const auto hdr_f = svpp::ir_pack::CreateIrPackHeader(
        fbb_fp, svpp::ir::kIrPackContainerVersion, kIrCacheSchemaVersion,
        kIrCacheLayoutFingerprint ^ 0x80ULL, fbb_fp.CreateString(""), -9, -9);
    svpp::ir_pack::FinishIrPackBuffer(fbb_fp, svpp::ir_pack::CreateIrPack(fbb_fp, hdr_f));
    const auto bad_fp =
        WrapSvpkEnvelope(std::span<const uint8_t>(fbb_fp.GetBufferPointer(), fbb_fp.GetSize()));
    auto r_fp = DeserializeSimDesignFromBuffer(bad_fp);
    ASSERT_FALSE(r_fp.has_value());
    EXPECT_EQ(r_fp.error().code, ErrorCode::kIo);
  }

  // Trailing garbage bytes must be rejected.
  std::vector<uint8_t> trailing = *buf1;
  trailing.push_back(0xAAu);
  auto r_trail = DeserializeSimDesignFromBuffer(trailing);
  ASSERT_FALSE(r_trail.has_value());
  EXPECT_EQ(r_trail.error().code, ErrorCode::kIo);
}

// =============================================================================
// 9. Timescale Stamping, Rescaling & 16-ID Relocation (incl. Template Guards)
// =============================================================================

TEST(SvppIrCacheGlsGateSwitchTest, RescaleDesignTimescaleClockingGlsAndGateSwitch) {
  svpp::ir::SimDesign d;
  d.timescale = {.unit_exp = -9, .precision_exp = -9};
  d.files.push_back(svpp::ir::SourceFileInfo{.id = 1u, .path = "dut.sv"});

  svpp::ir::SimScope sc_default;
  sc_default.id = ScopeId(0);
  sc_default.name = "dut";
  sc_default.full_path = "dut";
  sc_default.module_name = "dut";
  sc_default.has_timescale = false;
  sc_default.signals = {SignalId(0), SignalId(1)};
  sc_default.template_sig_table = {SignalId(0)};
  sc_default.template_arr_table = {ArrayId(0)};
  d.scopes.push_back(std::move(sc_default));

  svpp::ir::SimScope sc_explicit;
  sc_explicit.id = ScopeId(1);
  sc_explicit.parent = ScopeId(0);
  sc_explicit.name = "sub";
  sc_explicit.full_path = "dut.sub";
  sc_explicit.module_name = "sub";
  sc_explicit.timescale = {.unit_exp = -6, .precision_exp = -9};
  sc_explicit.has_timescale = true;
  d.scopes.push_back(std::move(sc_explicit));

  svpp::ir::SimSignal s0;
  s0.id = SignalId(0);
  s0.scope = ScopeId(0);
  s0.name = "sig0";
  s0.full_path = "dut.sig0";
  s0.width = 8u;
  s0.loc = svpp::SourceLoc{.file = 1u, .line = 10u, .column = 1u};
  d.signals.push_back(s0);

  svpp::ir::SimSignal s_pkg;
  s_pkg.id = SignalId(1);
  s_pkg.scope = ScopeId(0);
  s_pkg.name = "pvar";
  s_pkg.full_path = "my_pkg::pvar";
  s_pkg.width = 8u;
  s_pkg.enum_id = 0u;
  d.signals.push_back(s_pkg);

  d.signal_packed_dims[0u] = {{3, 0}, {1, 0}};
  svpp::ir::ClassFieldDim udim;
  udim.kind = svpp::ir::HvlKind::kAssocArray;
  udim.key_class_id = svpp::ClassId(0);
  udim.key_enum_id = 0u;
  d.signal_unpacked_dims[0u] = {udim};

  svpp::ir::SimArray arr;
  arr.id = ArrayId(0);
  arr.scope = ScopeId(0);
  arr.name = "mem";
  arr.full_path = "dut.mem";
  d.arrays.push_back(arr);

  svpp::ir::SimEnumDef enm;
  enm.id = 0u;
  enm.name = "e_t";
  d.enums.push_back(enm);

  svpp::ir::SimClassDef cls;
  cls.id = svpp::ClassId(0);
  cls.name = "C";
  d.classes.push_back(cls);
  d.class_by_name["C"] = svpp::ClassId(0);

  svpp::ir::SimCovergroup cg;
  cg.id = 0u;
  cg.name = "cg_t";
  d.covergroups.push_back(std::move(cg));
  d.covergroup_by_name["cg_t"] = 0u;

  // Subprograms: one without explicit timescale, one with explicit timescale.
  svpp::ir::SimSubprogram sub0;
  sub0.id = 0u;
  sub0.full_path = "dut.fn0";
  sub0.owner_scope = ScopeId(0);
  sub0.has_timescale = false;
  d.subprograms.push_back(std::move(sub0));

  svpp::ir::SimSubprogram sub1;
  sub1.id = 1u;
  sub1.full_path = "my_pkg::fn1";
  sub1.timescale = {.unit_exp = -6, .precision_exp = -9};
  sub1.has_timescale = true;
  d.subprograms.push_back(std::move(sub1));

  // Clocking block with default & per-signal skews.
  svpp::ir::SimClockingBlock cb;
  cb.name = "cb";
  cb.owner_scope = ScopeId(0);
  cb.clock_sig = SignalId(0);
  cb.input_skew = 2u;
  cb.output_skew = 5u;
  cb.input_skews["d"] = 3u;
  cb.output_skews["q"] = 7u;
  d.clockings.push_back(std::move(cb));

  // Process with embedded clocking skews + FormatPrintInfo + EventWait sequence_monitor.
  {
    auto block = std::make_unique<svpp::ir::IrStmt>();
    svpp::ir::BlockIrStmt b;

    // 1) SignalLval with clocking->skew + ObjFieldReadIrExpr with input_skew + FormatPrintInfo.
    auto rhs = std::make_unique<svpp::ir::IrExpr>();
    rhs->node = svpp::ir::ObjFieldReadIrExpr{
        .obj_expr = nullptr, .field_name = "d", .preponed_sample = true, .input_skew = 4u};
    rhs->format_print = std::make_unique<svpp::ir::FormatPrintInfo>();
    rhs->format_print->enum_id = 0u;
    rhs->format_print->array_id = ArrayId(0);
    svpp::ir::PrintFieldInfo pf;
    pf.name = "sub";
    pf.enum_id = 0u;
    rhs->format_print->members.push_back(std::move(pf));

    svpp::ir::SignalLval slv;
    slv.signal = SignalId(0);
    slv.EnsureClocking().skew = 9u;
    slv.clocking->block_id = 0u;
    svpp::ir::IrLvalue lv1;
    lv1.target = std::move(slv);
    auto a1 = std::make_unique<svpp::ir::IrStmt>();
    a1->node =
        svpp::ir::AssignIrStmt{.non_blocking = true, .lhs = std::move(lv1), .rhs = std::move(rhs)};
    b.stmts.push_back(std::move(a1));

    // 2) ObjFieldLval with clocking_skew near saturation.
    auto ofl = std::make_unique<svpp::ir::ObjFieldLval>();
    ofl->field_name = "q";
    ofl->clocking_skew = std::numeric_limits<uint64_t>::max() / 10u;
    svpp::ir::IrLvalue lv2;
    lv2.target = std::move(ofl);
    auto a2 = std::make_unique<svpp::ir::IrStmt>();
    a2->node = svpp::ir::AssignIrStmt{.non_blocking = true, .lhs = std::move(lv2), .rhs = nullptr};
    b.stmts.push_back(std::move(a2));

    // 3) EventWaitIrStmt with sequence_monitor.
    auto ew = std::make_unique<svpp::ir::IrStmt>();
    ew->node = svpp::ir::EventWaitIrStmt{.sequence_monitor = 0u, .body = nullptr};
    b.stmts.push_back(std::move(ew));

    block->node = std::move(b);
    svpp::ir::SimProcess proc;
    proc.id = ProcessId(0);
    proc.scope = ScopeId(0);
    proc.kind = svpp::ir::SimProcessKind::kInitial;
    proc.body = std::move(block);
    d.processes.push_back(std::move(proc));
  }

  // ProcessTemplate using tagged template slots (MUST NOT be remapped!).
  {
    svpp::ir::ProcessTemplate tmpl;
    tmpl.id = svpp::ir::TemplateId(0);
    auto rd = std::make_unique<svpp::ir::IrExpr>();
    rd->node = svpp::ir::ArrayReadExpr{.array = svpp::ir::MakeTemplateArraySlot(0u)};
    svpp::ir::IrLvalue tlv;
    tlv.target = svpp::ir::SignalLval{.signal = svpp::ir::MakeTemplateSignalSlot(0u)};
    auto st = std::make_unique<svpp::ir::IrStmt>();
    st->node = svpp::ir::AssignIrStmt{.lhs = std::move(tlv), .rhs = std::move(rd)};
    tmpl.body = std::move(st);
    d.process_templates.push_back(std::move(tmpl));
  }

  // GLS & GateSwitch entries with unit_to_precision_scale.
  d.gls.udp_defs.push_back(svpp::ir::UdpDefIR{.name = "u0"});
  d.gls.udp_def_by_name["u0"] = 0u;
  d.gls.udp_instances.push_back(svpp::ir::UdpInstanceIR{.udp_def_idx = 0u,
                                                        .parent_scope = ScopeId(0),
                                                        .output_sig = SignalId(0),
                                                        .inst_path = "dut.u0",
                                                        .unit_to_precision_scale = 1.5});
  d.gls.specify_paths.push_back(svpp::ir::SpecifyPathIR{.scope = ScopeId(0),
                                                        .scope_path = "dut",
                                                        .src_sig = SignalId(0),
                                                        .dst_sig = SignalId(0),
                                                        .unit_to_precision_scale = 2.5});
  d.gls.timing_checks.push_back(svpp::ir::TimingCheckIR{.scope = ScopeId(0),
                                                        .scope_path = "dut",
                                                        .ref_sig = SignalId(0),
                                                        .data_sig = SignalId(0),
                                                        .unit_to_precision_scale = 3.5});

  d.gate_switch.switches.push_back(
      svpp::ir::SwitchPrimitiveIR{.scope = ScopeId(0), .unit_to_precision_scale = 4.5});
  d.gate_switch.net_meta.push_back(svpp::ir::NetStrengthDelayIR{
      .net = NetId(0), .signal = SignalId(0), .unit_to_precision_scale = 5.5});
  d.gate_switch.net_meta_by_net[0u] = 0u;
  d.gate_switch.driver_meta.push_back(
      svpp::ir::DriverStrengthDelayIR{.net = NetId(0),
                                      .driver = DriverId(0),
                                      .direct_signal = SignalId(0),
                                      .proc = ProcessId(0),
                                      .scope = ScopeId(0),
                                      .unit_to_precision_scale = 6.5});
  d.gate_switch.driver_meta_by_key[svpp::ir::GateSwitchIR::MakeDriverKey(NetId(0), DriverId(0))] =
      0u;
  d.gate_switch.driver_meta_by_proc[0u] = 0u;

  // 1) StampMissingTimescales.
  svpp::ir::StampMissingTimescales(d);
  EXPECT_TRUE(d.scopes[0].has_timescale);
  EXPECT_EQ(d.scopes[0].timescale.unit_exp, -9);
  EXPECT_EQ(d.scopes[1].timescale.unit_exp, -6);
  EXPECT_TRUE(d.subprograms[0].has_timescale);
  EXPECT_EQ(d.subprograms[0].timescale.unit_exp, -9);
  EXPECT_EQ(d.subprograms[1].timescale.unit_exp, -6);

  // 2) RescaleDesignTimescale guards & exact rescaling (1ns -> 1ps, factor 1000).
  EXPECT_TRUE(svpp::ir::RescaleDesignTimescale(d, -9).has_value());
  auto coarse_err = svpp::ir::RescaleDesignTimescale(d, -6);
  ASSERT_FALSE(coarse_err.has_value());
  EXPECT_EQ(coarse_err.error().code, ErrorCode::kInvalidOption);
  auto huge_err = svpp::ir::RescaleDesignTimescale(d, -30);
  ASSERT_FALSE(huge_err.has_value());
  EXPECT_EQ(huge_err.error().code, ErrorCode::kInvalidOption);

  ASSERT_TRUE(svpp::ir::RescaleDesignTimescale(d, -12).has_value());
  EXPECT_EQ(d.timescale.precision_exp, -12);
  EXPECT_EQ(d.clockings[0].input_skew, 2000u);
  EXPECT_EQ(d.clockings[0].output_skew, 5000u);
  EXPECT_EQ(d.clockings[0].input_skews.at("d"), 3000u);
  EXPECT_EQ(d.clockings[0].output_skews.at("q"), 7000u);

  const auto& blk_stmts = std::get<svpp::ir::BlockIrStmt>(d.processes[0].body->node).stmts;
  const auto& a1 = std::get<svpp::ir::AssignIrStmt>(blk_stmts[0]->node);
  EXPECT_EQ(std::get<svpp::ir::SignalLval>(a1.lhs.target).ClockingSkew(), 9000u);
  EXPECT_EQ(std::get<svpp::ir::ObjFieldReadIrExpr>(a1.rhs->node).input_skew, 4000u);
  const auto& a2 = std::get<svpp::ir::AssignIrStmt>(blk_stmts[1]->node);
  EXPECT_EQ(svpp::ir::GetBoxedIf<svpp::ir::ObjFieldLval>(a2.lhs.target)->clocking_skew,
            std::numeric_limits<uint64_t>::max());

  EXPECT_DOUBLE_EQ(d.gls.udp_instances[0].unit_to_precision_scale, 1500.0);
  EXPECT_DOUBLE_EQ(d.gls.specify_paths[0].unit_to_precision_scale, 2500.0);
  EXPECT_DOUBLE_EQ(d.gls.timing_checks[0].unit_to_precision_scale, 3500.0);
  EXPECT_DOUBLE_EQ(d.gate_switch.switches[0].unit_to_precision_scale, 4500.0);
  EXPECT_DOUBLE_EQ(d.gate_switch.net_meta[0].unit_to_precision_scale, 5500.0);
  EXPECT_DOUBLE_EQ(d.gate_switch.driver_meta[0].unit_to_precision_scale, 6500.0);

  // 3) RemapSimDesignIds: verify all offsets, template slot guard, side maps & path reprefix.
  svpp::ir::IdRelocationTable reloc;
  reloc.file_offset = 5u;
  reloc.scope_offset = 10u;
  reloc.signal_offset = 20u;
  reloc.array_offset = 30u;
  reloc.net_offset = 40u;
  reloc.process_offset = 50u;
  reloc.template_offset = 60u;
  reloc.subprogram_offset = 70u;
  reloc.class_offset = 80u;
  reloc.enum_offset = 90u;
  reloc.covergroup_offset = 100u;
  reloc.clocking_offset = 110u;
  reloc.assertion_offset = 120u;
  reloc.udp_def_offset = 130u;
  reloc.old_root_prefix = "dut";
  reloc.new_root_prefix = "tb.u_dut";

  svpp::ir::RemapSimDesignIds(d, reloc);
  EXPECT_EQ(d.files[0].id, 6u);
  EXPECT_EQ(d.signals[0].loc.file, 6u);
  EXPECT_EQ(d.signals[1].loc.file, 0u);  // Unknown FileId 0 stays 0.
  EXPECT_EQ(d.scopes[0].id, ScopeId(10));
  EXPECT_FALSE(d.scopes[0].parent.IsValid());  // Invalid stays Invalid.
  EXPECT_EQ(d.scopes[0].full_path, "tb.u_dut");
  EXPECT_EQ(d.scopes[1].full_path, "tb.u_dut.sub");
  EXPECT_EQ(d.scopes[0].template_sig_table[0], SignalId(20));
  EXPECT_EQ(d.scopes[0].template_arr_table[0], ArrayId(30));
  EXPECT_EQ(d.signals[0].full_path, "tb.u_dut.sig0");
  EXPECT_EQ(d.signals[1].full_path, "my_pkg::pvar");  // pkg::* excluded from reprefix.
  EXPECT_EQ(d.subprograms[0].full_path, "tb.u_dut.fn0");
  EXPECT_EQ(d.subprograms[1].full_path, "my_pkg::fn1");
  EXPECT_TRUE(d.signal_packed_dims.contains(20u));
  ASSERT_TRUE(d.signal_unpacked_dims.contains(20u));
  EXPECT_EQ(d.signal_unpacked_dims.at(20u)[0].key_class_id, svpp::ClassId(80));
  EXPECT_EQ(d.signal_unpacked_dims.at(20u)[0].key_enum_id, 90u);
  EXPECT_EQ(d.class_by_name.at("C"), svpp::ClassId(80));
  EXPECT_EQ(d.covergroup_by_name.at("cg_t"), 100u);
  EXPECT_EQ(d.gls.udp_def_by_name.at("u0"), 130u);
  EXPECT_EQ(d.gls.udp_instances[0].inst_path, "tb.u_dut.u0");
  EXPECT_EQ(d.gate_switch.net_meta_by_net.at(40u), 0u);
  EXPECT_EQ(d.gate_switch.driver_meta_by_proc.at(50u), 0u);
  EXPECT_EQ(d.gate_switch.driver_meta_by_key.at(
                svpp::ir::GateSwitchIR::MakeDriverKey(NetId(40), DriverId(0))),
            0u);

  // Verify embedded FormatPrintInfo, clocking block_id, and sequence_monitor remapped.
  const auto& rem_stmts = std::get<svpp::ir::BlockIrStmt>(d.processes[0].body->node).stmts;
  const auto& rem_a1 = std::get<svpp::ir::AssignIrStmt>(rem_stmts[0]->node);
  EXPECT_EQ(std::get<svpp::ir::SignalLval>(rem_a1.lhs.target).ClockingBlockId(), 110u);
  EXPECT_EQ(rem_a1.rhs->format_print->enum_id, 90u);
  EXPECT_EQ(rem_a1.rhs->format_print->array_id, ArrayId(30));
  EXPECT_EQ(rem_a1.rhs->format_print->members[0].enum_id, 90u);
  EXPECT_EQ(std::get<svpp::ir::EventWaitIrStmt>(rem_stmts[2]->node).sequence_monitor, 120u);

  // CRITICAL: template-relative signal/array slots inside ProcessTemplate MUST stay unremapped!
  const auto& t_asn = std::get<svpp::ir::AssignIrStmt>(d.process_templates[0].body->node);
  EXPECT_EQ(std::get<svpp::ir::SignalLval>(t_asn.lhs.target).signal,
            svpp::ir::MakeTemplateSignalSlot(0u));
  EXPECT_EQ(std::get<svpp::ir::ArrayReadExpr>(t_asn.rhs->node).array,
            svpp::ir::MakeTemplateArraySlot(0u));
}

// =============================================================================
// 10. MSIE-Lite Primary + Overlay Linker (Single/Multi, Inout, XMR, Force, Bind)
// =============================================================================

TEST(SvppIrCacheGlsGateSwitchTest, LinkPrimaryAndOverlaySingleMultiInstanceInoutXmrAndBind) {
  auto make_const = [](uint32_t w, uint64_t v) {
    auto e = std::make_unique<svpp::ir::IrExpr>();
    e->cached_width = w;
    e->node = svpp::ir::ConstExpr{.value = Logic4::FromU64(w, v, false)};
    return e;
  };
  auto make_str = [](std::string s) {
    auto e = std::make_unique<svpp::ir::IrExpr>();
    e->node = svpp::ir::StringConstExpr{.value = std::move(s)};
    return e;
  };
  auto make_sig_rd = [](SignalId s, uint32_t w) {
    auto e = std::make_unique<svpp::ir::IrExpr>();
    e->cached_width = w;
    e->node = svpp::ir::SignalReadExpr{.signal = s};
    return e;
  };
  auto make_assign = [](SignalId dst, uint32_t w, svpp::ir::IrExprPtr rhs) {
    svpp::ir::IrLvalue lv;
    lv.width = w;
    lv.four_state = true;
    lv.target = svpp::ir::SignalLval{.signal = dst};
    auto st = std::make_unique<svpp::ir::IrStmt>();
    st->node =
        svpp::ir::AssignIrStmt{.non_blocking = false, .lhs = std::move(lv), .rhs = std::move(rhs)};
    return st;
  };
  auto make_delay = [](uint64_t d) {
    auto e = std::make_unique<svpp::ir::IrExpr>();
    e->cached_width = 32u;
    e->node = svpp::ir::ConstExpr{.value = Logic4::FromU64(32u, d, false)};
    auto st = std::make_unique<svpp::ir::IrStmt>();
    st->node = svpp::ir::DelayIrStmt{.delay = std::move(e), .body = nullptr};
    return st;
  };
  auto make_sig = [](SignalId id, ScopeId sc, std::string name, std::string path, uint32_t w,
                     uint64_t init, bool is_port = false, bool is_in = false, bool is_io = false) {
    svpp::ir::SimSignal s;
    s.id = id;
    s.scope = sc;
    s.name = std::move(name);
    s.full_path = std::move(path);
    s.width = w;
    s.msb = static_cast<int32_t>(w - 1u);
    s.is_port = is_port;
    s.is_input_port = is_in;
    s.is_inout = is_io;
    s.init_val = Logic4::FromU64(w, init, false);
    return s;
  };

  // Build synthetic Primary DUT `mini_dut` (timescale 1ns/1ns):
  //   out_y = in_a + shared_pkg::bias + 1
  //   io_bus (wor net) driven with 8'hA0 by Primary
  //   secret_reg initialized via is_var_init to 8'h33
  //   $unit::priv_val = 8'h77
  auto build_primary = [&]() {
    svpp::ir::SimDesign p;
    p.timescale = {.unit_exp = -9, .precision_exp = -9};
    svpp::ir::SimScope root;
    root.id = ScopeId(0);
    root.name = "mini_dut";
    root.full_path = "mini_dut";
    root.module_name = "mini_dut";
    root.signals = {SignalId(0), SignalId(1), SignalId(2), SignalId(3)};
    p.scopes.push_back(std::move(root));

    p.signals.push_back(
        make_sig(SignalId(0), ScopeId(0), "in_a", "mini_dut.in_a", 8u, 0u, true, true));
    p.signals.push_back(make_sig(SignalId(1), ScopeId(0), "out_y", "mini_dut.out_y", 8u, 0u, true));
    auto io_s =
        make_sig(SignalId(2), ScopeId(0), "io_bus", "mini_dut.io_bus", 8u, 0u, true, false, true);
    io_s.net_kind = NetKind::kWor;
    io_s.backing_net = NetId(0);
    p.signals.push_back(std::move(io_s));
    p.signals.push_back(
        make_sig(SignalId(3), ScopeId(0), "secret_reg", "mini_dut.secret_reg", 8u, 0u));
    p.signals.push_back(
        make_sig(SignalId(4), ScopeId::Invalid(), "bias", "shared_pkg::bias", 8u, 0u));
    p.signals.push_back(
        make_sig(SignalId(5), ScopeId::Invalid(), "priv_val", "$unit::priv_val", 8u, 0x77u));

    svpp::ir::SimNet io_net;
    io_net.id = NetId(0);
    io_net.signal = SignalId(2);
    io_net.kind = NetKind::kWor;
    io_net.width = 8u;
    io_net.drivers.push_back(
        svpp::ir::NetDriverSlot{.id = DriverId(0), .bit_lsb = 0u, .width = 8u});
    p.nets.push_back(std::move(io_net));

    // P0 (behavioral): assign out_y = in_a + shared_pkg::bias + 8'd1
    {
      auto add1 = std::make_unique<svpp::ir::IrExpr>();
      add1->node = svpp::ir::BinaryIrExpr{.op = svpp::ir::IrBinaryOp::kAdd,
                                          .lhs = make_sig_rd(SignalId(0), 8u),
                                          .rhs = make_sig_rd(SignalId(4), 8u)};
      auto add2 = std::make_unique<svpp::ir::IrExpr>();
      add2->node = svpp::ir::BinaryIrExpr{
          .op = svpp::ir::IrBinaryOp::kAdd, .lhs = std::move(add1), .rhs = make_const(8u, 1u)};
      svpp::ir::SimProcess pr;
      pr.id = ProcessId(0);
      pr.scope = ScopeId(0);
      pr.kind = svpp::ir::SimProcessKind::kContinuousAssign;
      pr.sensitivity = {{.signal = SignalId(0), .edge = svpp::ir::IrEdge::kLevel},
                        {.signal = SignalId(4), .edge = svpp::ir::IrEdge::kLevel}};
      pr.body = make_assign(SignalId(1), 8u, std::move(add2));
      pr.read_signals = {SignalId(0), SignalId(4)};
      pr.write_signals = {SignalId(1)};
      p.processes.push_back(std::move(pr));
    }
    // P1 (behavioral): net-driving assign io_bus = 8'hA0
    {
      svpp::ir::SimProcess pr;
      pr.id = ProcessId(1);
      pr.scope = ScopeId(0);
      pr.kind = svpp::ir::SimProcessKind::kContinuousAssign;
      pr.cont_rhs = make_const(8u, 0xA0u);
      pr.cont_net_target =
          svpp::ir::NetDriverTarget{.net = NetId(0), .driver = DriverId(0), .width = 8u};
      pr.write_signals = {SignalId(2)};
      p.processes.push_back(std::move(pr));
    }
    // P2 (is_var_init inside DUT): secret_reg = 8'h33
    {
      svpp::ir::SimProcess pr;
      pr.id = ProcessId(2);
      pr.scope = ScopeId(0);
      pr.kind = svpp::ir::SimProcessKind::kInitial;
      pr.is_var_init = true;
      pr.body = make_assign(SignalId(3), 8u, make_const(8u, 0x33u));
      pr.write_signals = {SignalId(3)};
      p.processes.push_back(std::move(pr));
    }
    // P3 (duplicate pkg is_var_init — must be skipped when deduplicated against TB!):
    {
      svpp::ir::SimProcess pr;
      pr.id = ProcessId(3);
      pr.scope = ScopeId::Invalid();
      pr.kind = svpp::ir::SimProcessKind::kInitial;
      pr.is_var_init = true;
      pr.body = make_assign(SignalId(4), 8u, make_const(8u, 0xFFu));
      pr.write_signals = {SignalId(4)};
      p.processes.push_back(std::move(pr));
    }
    p.RebuildPathIndices();
    return p;
  };

  const svpp::ir::SimDesign primary_dut = build_primary();

  // --- Subcase A: Single instance with inout net merge, XMR, force/release, bind, pkg dedup ---
  {
    svpp::ir::SimDesign tb;
    tb.timescale = {.unit_exp = -9, .precision_exp = -12};  // Finer than Primary (-9)!

    svpp::ir::SimScope sc_tb{
        .id = ScopeId(0), .name = "tb_top", .full_path = "tb_top", .module_name = "tb_top"};
    sc_tb.children = {ScopeId(1)};
    sc_tb.signals = {SignalId(0), SignalId(1)};
    svpp::ir::SimScope sc_stub{.id = ScopeId(1),
                               .parent = ScopeId(0),
                               .name = "u_dut",
                               .full_path = "tb_top.u_dut",
                               .module_name = "mini_dut"};
    sc_stub.children = {ScopeId(2)};  // TB `bind` checker instance!
    sc_stub.signals = {SignalId(2), SignalId(3), SignalId(4)};
    sc_stub.signal_aliases = {0u};
    svpp::ir::SimScope sc_bind{.id = ScopeId(2),
                               .parent = ScopeId(1),
                               .name = "u_chk",
                               .full_path = "tb_top.u_dut.u_chk",
                               .module_name = "dut_chk"};
    sc_bind.signals = {SignalId(5)};
    tb.scopes = {std::move(sc_tb), std::move(sc_stub), std::move(sc_bind)};

    // Signals: 0=tb_in, 1=tb_bus(wor), 2=stub.in_a, 3=stub.out_y, 4=stub.secret_reg, 5=u_chk.obs,
    //          6=shared_pkg::bias, 7=$unit::priv_val
    tb.signals.push_back(make_sig(SignalId(0), ScopeId(0), "tb_in", "tb_top.tb_in", 8u, 0u));
    auto tb_bus = make_sig(SignalId(1), ScopeId(0), "tb_bus", "tb_top.tb_bus", 8u, 0u);
    tb_bus.net_kind = NetKind::kWor;
    tb_bus.backing_net = NetId(0);
    tb.signals.push_back(std::move(tb_bus));
    tb.signals.push_back(
        make_sig(SignalId(2), ScopeId(1), "in_a", "tb_top.u_dut.in_a", 8u, 0u, true, true));
    tb.signals.push_back(
        make_sig(SignalId(3), ScopeId(1), "out_y", "tb_top.u_dut.out_y", 8u, 0u, true));
    tb.signals.push_back(
        make_sig(SignalId(4), ScopeId(1), "secret_reg", "tb_top.u_dut.secret_reg", 8u, 0u));
    tb.signals.push_back(
        make_sig(SignalId(5), ScopeId(2), "obs", "tb_top.u_dut.u_chk.obs", 8u, 0u));
    tb.signals.push_back(
        make_sig(SignalId(6), ScopeId::Invalid(), "bias", "shared_pkg::bias", 8u, 0u));
    tb.signals.push_back(
        make_sig(SignalId(7), ScopeId::Invalid(), "priv_val", "$unit::priv_val", 8u, 0x22u));

    tb.signal_aliases.push_back(svpp::ir::SimSignalAlias{.scope = ScopeId(1),
                                                         .name = "io_bus",
                                                         .full_path = "tb_top.u_dut.io_bus",
                                                         .target = SignalId(1),
                                                         .net_kind = NetKind::kWor,
                                                         .is_port = true,
                                                         .is_inout = true});

    svpp::ir::SimNet tb_net{
        .id = NetId(0), .signal = SignalId(1), .kind = NetKind::kWor, .width = 8u};
    tb_net.drivers.push_back(
        svpp::ir::NetDriverSlot{.id = DriverId(0), .bit_lsb = 0u, .width = 8u});
    tb.nets.push_back(std::move(tb_net));

    // P0: TB pkg var_init: shared_pkg::bias = 8'h10 (16)
    {
      svpp::ir::SimProcess pr;
      pr.id = ProcessId(0);
      pr.scope = ScopeId::Invalid();
      pr.kind = svpp::ir::SimProcessKind::kInitial;
      pr.is_var_init = true;
      pr.body = make_assign(SignalId(6), 8u, make_const(8u, 0x10u));
      pr.write_signals = {SignalId(6)};
      tb.processes.push_back(std::move(pr));
    }
    // P1: TB port assign stub.in_a = tb_in
    {
      svpp::ir::SimProcess pr;
      pr.id = ProcessId(1);
      pr.scope = ScopeId(0);
      pr.kind = svpp::ir::SimProcessKind::kContinuousAssign;
      pr.sensitivity = {{.signal = SignalId(0), .edge = svpp::ir::IrEdge::kLevel}};
      pr.body = make_assign(SignalId(2), 8u, make_sig_rd(SignalId(0), 8u));
      pr.read_signals = {SignalId(0)};
      pr.write_signals = {SignalId(2)};
      tb.processes.push_back(std::move(pr));
    }
    // P2: TB net driver: tb_bus = 8'h05 (merges with Primary's 8'hA0 -> 8'hA5 on wor net)
    {
      svpp::ir::SimProcess pr;
      pr.id = ProcessId(2);
      pr.scope = ScopeId(0);
      pr.kind = svpp::ir::SimProcessKind::kContinuousAssign;
      pr.cont_rhs = make_const(8u, 0x05u);
      pr.cont_net_target =
          svpp::ir::NetDriverTarget{.net = NetId(0), .driver = DriverId(0), .width = 8u};
      pr.write_signals = {SignalId(1)};
      tb.processes.push_back(std::move(pr));
    }
    // P3: Bind checker continuous assign: u_chk.obs = stub.out_y
    {
      svpp::ir::SimProcess pr;
      pr.id = ProcessId(3);
      pr.scope = ScopeId(2);
      pr.kind = svpp::ir::SimProcessKind::kContinuousAssign;
      pr.sensitivity = {{.signal = SignalId(3), .edge = svpp::ir::IrEdge::kLevel}};
      pr.body = make_assign(SignalId(5), 8u, make_sig_rd(SignalId(3), 8u));
      pr.read_signals = {SignalId(3)};
      pr.write_signals = {SignalId(5)};
      tb.processes.push_back(std::move(pr));
    }
    // P4: TB initial sequence driving tb_in, checking XMR/bind/inout, forcing & releasing
    // secret_reg.
    {
      svpp::ir::BlockIrStmt blk;
      blk.stmts.push_back(make_assign(SignalId(0), 8u, make_const(8u, 4u)));
      blk.stmts.push_back(make_delay(1u));
      {
        auto disp = std::make_unique<svpp::ir::IrStmt>();
        svpp::ir::DisplayIrStmt dstmt{.kind = svpp::ir::DisplayKind::kDisplay};
        dstmt.args.push_back(make_str("A=%0d,OBS=%0d,BUS=%02x,XMR=%02x,UNIT=%02x"));
        dstmt.args.push_back(make_sig_rd(SignalId(3), 8u));
        dstmt.args.push_back(make_sig_rd(SignalId(5), 8u));
        dstmt.args.push_back(make_sig_rd(SignalId(1), 8u));
        dstmt.args.push_back(make_sig_rd(SignalId(4), 8u));
        dstmt.args.push_back(make_sig_rd(SignalId(7), 8u));
        disp->node = std::move(dstmt);
        blk.stmts.push_back(std::move(disp));
      }
      {
        auto frc = std::make_unique<svpp::ir::IrStmt>();
        frc->node = svpp::ir::ForceReleaseIrStmt{.kind = svpp::ir::ForceReleaseIrStmt::Kind::kForce,
                                                 .signal = SignalId(4),
                                                 .rhs = make_const(8u, 0xEEu)};
        blk.stmts.push_back(std::move(frc));
      }
      blk.stmts.push_back(make_delay(1u));
      {
        auto disp = std::make_unique<svpp::ir::IrStmt>();
        svpp::ir::DisplayIrStmt dstmt{.kind = svpp::ir::DisplayKind::kDisplay};
        dstmt.args.push_back(make_str("FRC=%02x"));
        dstmt.args.push_back(make_sig_rd(SignalId(4), 8u));
        disp->node = std::move(dstmt);
        blk.stmts.push_back(std::move(disp));
      }
      {
        auto rel = std::make_unique<svpp::ir::IrStmt>();
        rel->node = svpp::ir::ForceReleaseIrStmt{
            .kind = svpp::ir::ForceReleaseIrStmt::Kind::kRelease, .signal = SignalId(4)};
        blk.stmts.push_back(std::move(rel));
      }
      auto fin = std::make_unique<svpp::ir::IrStmt>();
      fin->node = svpp::ir::FinishIrStmt{};
      blk.stmts.push_back(std::move(fin));
      auto body = std::make_unique<svpp::ir::IrStmt>();
      body->node = std::move(blk);

      svpp::ir::SimProcess pr;
      pr.id = ProcessId(4);
      pr.scope = ScopeId(0);
      pr.kind = svpp::ir::SimProcessKind::kInitial;
      pr.body = std::move(body);
      tb.processes.push_back(std::move(pr));
    }
    tb.RebuildPathIndices();

    auto linked = svpp::ir::LinkPrimaryAndOverlay(
        primary_dut, std::move(tb), svpp::ir::LinkSplitOptions{.primary_top_module = "mini_dut"});
    ASSERT_TRUE(linked.has_value()) << linked.error().Format();
    EXPECT_EQ(linked->mounted_instances, 1u);
    EXPECT_GE(linked->remapped_signals, 4u);
    EXPECT_EQ(linked->merged_inout_nets, 1u);
    EXPECT_GE(linked->deduped_pkg_syms, 1u);
    EXPECT_EQ(linked->design.timescale.precision_exp, -12);

    // Verify `$unit` isolation and `bind` reparenting.
    EXPECT_TRUE(linked->design.FindSignal("$unit::priv_val").has_value());
    EXPECT_TRUE(linked->design.FindSignal("$unit_primary::priv_val").has_value());
    EXPECT_NE(*linked->design.FindSignal("$unit::priv_val"),
              *linked->design.FindSignal("$unit_primary::priv_val"));
    const auto mounted_dut_sc = linked->design.FindScope("tb_top.u_dut");
    const auto bind_chk_sc = linked->design.FindScope("tb_top.u_dut.u_chk");
    ASSERT_TRUE(mounted_dut_sc.has_value());
    ASSERT_TRUE(bind_chk_sc.has_value());
    EXPECT_EQ(linked->design.scopes[bind_chk_sc->Index()].parent, *mounted_dut_sc);

    // Verify all `is_var_init` processes precede behavioral processes.
    bool saw_behavioral = false;
    for (const auto& pr : linked->design.processes) {
      if (!pr.is_var_init) {
        saw_behavioral = true;
      } else {
        EXPECT_FALSE(saw_behavioral) << "is_var_init process appeared after behavioral process";
      }
    }

    // End-to-end simulation in Kernel!
    const auto sim_res = RunDesign(linked->design);
    EXPECT_NE(sim_res.stdout_text.find("A=21,OBS=21,BUS=a5,XMR=33,UNIT=22"), std::string::npos)
        << sim_res.stdout_text;
    EXPECT_NE(sim_res.stdout_text.find("FRC=ee"), std::string::npos) << sim_res.stdout_text;
  }

  // --- Subcase B: Multi-instance mounting (2 independent instances `u_dut0` & `u_dut1`) ---
  {
    svpp::ir::SimDesign tb;
    tb.timescale = {.unit_exp = -9, .precision_exp = -9};
    svpp::ir::SimScope sc_tb{
        .id = ScopeId(0), .name = "tb_top", .full_path = "tb_top", .module_name = "tb_top"};
    sc_tb.children = {ScopeId(1), ScopeId(2)};
    svpp::ir::SimScope sc_d0{.id = ScopeId(1),
                             .parent = ScopeId(0),
                             .name = "u_dut0",
                             .full_path = "tb_top.u_dut0",
                             .module_name = "mini_dut"};
    sc_d0.signals = {SignalId(0), SignalId(1), SignalId(5)};
    svpp::ir::SimScope sc_d1{.id = ScopeId(2),
                             .parent = ScopeId(0),
                             .name = "u_dut1",
                             .full_path = "tb_top.u_dut1",
                             .module_name = "mini_dut"};
    sc_d1.signals = {SignalId(2), SignalId(3), SignalId(6)};
    tb.scopes = {std::move(sc_tb), std::move(sc_d0), std::move(sc_d1)};

    tb.signals.push_back(
        make_sig(SignalId(0), ScopeId(1), "in_a", "tb_top.u_dut0.in_a", 8u, 0u, true, true));
    tb.signals.push_back(
        make_sig(SignalId(1), ScopeId(1), "out_y", "tb_top.u_dut0.out_y", 8u, 0u, true));
    tb.signals.push_back(
        make_sig(SignalId(2), ScopeId(2), "in_a", "tb_top.u_dut1.in_a", 8u, 0u, true, true));
    tb.signals.push_back(
        make_sig(SignalId(3), ScopeId(2), "out_y", "tb_top.u_dut1.out_y", 8u, 0u, true));
    tb.signals.push_back(
        make_sig(SignalId(4), ScopeId::Invalid(), "bias", "shared_pkg::bias", 8u, 0x10u));
    tb.signals.push_back(make_sig(SignalId(5), ScopeId(1), "io_bus", "tb_top.u_dut0.io_bus", 8u, 0u,
                                  true, false, true));
    tb.signals.push_back(make_sig(SignalId(6), ScopeId(2), "io_bus", "tb_top.u_dut1.io_bus", 8u, 0u,
                                  true, false, true));

    svpp::ir::BlockIrStmt blk;
    blk.stmts.push_back(make_assign(SignalId(0), 8u, make_const(8u, 1u)));
    blk.stmts.push_back(make_assign(SignalId(2), 8u, make_const(8u, 2u)));
    blk.stmts.push_back(make_delay(1u));
    auto disp = std::make_unique<svpp::ir::IrStmt>();
    svpp::ir::DisplayIrStmt dstmt{.kind = svpp::ir::DisplayKind::kDisplay};
    dstmt.args.push_back(make_str("MULTI=%0d,%0d"));
    dstmt.args.push_back(make_sig_rd(SignalId(1), 8u));
    dstmt.args.push_back(make_sig_rd(SignalId(3), 8u));
    disp->node = std::move(dstmt);
    blk.stmts.push_back(std::move(disp));
    auto fin = std::make_unique<svpp::ir::IrStmt>();
    fin->node = svpp::ir::FinishIrStmt{};
    blk.stmts.push_back(std::move(fin));
    auto body = std::make_unique<svpp::ir::IrStmt>();
    body->node = std::move(blk);
    svpp::ir::SimProcess pr{.id = ProcessId(0),
                            .scope = ScopeId(0),
                            .kind = svpp::ir::SimProcessKind::kInitial,
                            .body = std::move(body)};
    tb.processes.push_back(std::move(pr));
    tb.RebuildPathIndices();

    auto linked = svpp::ir::LinkPrimaryAndOverlay(
        primary_dut, std::move(tb), svpp::ir::LinkSplitOptions{.primary_top_module = "mini_dut"});
    ASSERT_TRUE(linked.has_value()) << linked.error().Format();
    EXPECT_EQ(linked->mounted_instances, 2u);
    const auto sim_res = RunDesign(linked->design);
    EXPECT_NE(sim_res.stdout_text.find("MULTI=18,19"), std::string::npos) << sim_res.stdout_text;
  }

  // --- Subcase C: Error handling (missing stub & incompatible package signal) ---
  {
    svpp::ir::SimDesign empty_tb;
    auto err = svpp::ir::LinkPrimaryAndOverlay(
        primary_dut, std::move(empty_tb),
        svpp::ir::LinkSplitOptions{.primary_top_module = "mini_dut"});
    ASSERT_FALSE(err.has_value());
    EXPECT_EQ(err.error().code, ErrorCode::kInvalidOption);

    svpp::ir::SimDesign bad_pkg_tb;
    bad_pkg_tb.scopes.push_back(svpp::ir::SimScope{
        .id = ScopeId(0), .name = "u", .full_path = "u", .module_name = "mini_dut"});
    bad_pkg_tb.signals.push_back(
        make_sig(SignalId(0), ScopeId::Invalid(), "bias", "shared_pkg::bias", 16u, 0u));
    bad_pkg_tb.RebuildPathIndices();
    auto err2 = svpp::ir::LinkPrimaryAndOverlay(
        primary_dut, std::move(bad_pkg_tb),
        svpp::ir::LinkSplitOptions{.primary_top_module = "mini_dut"});
    ASSERT_FALSE(err2.has_value());
    EXPECT_EQ(err2.error().code, ErrorCode::kElaboration);
  }
}

// =============================================================================
// 11. Relocation of `kSeqTriggered` Monitor ID & `ConstraintExpr::loc`
// =============================================================================

TEST(SvppIrCacheGlsGateSwitchTest, RelocateSeqTriggeredAndConstraintExprLoc) {
  svpp::ir::SimDesign d;
  d.files.push_back(svpp::ir::SourceFileInfo{.id = 1u, .path = "dut.sv"});

  // Process holding a `SysFuncKind::kSeqTriggered` expression with ConstExpr assertion_id = 3.
  {
    auto arg0 = std::make_unique<svpp::ir::IrExpr>();
    arg0->cached_width = 32u;
    arg0->node = svpp::ir::ConstExpr{.value = Logic4::FromU64(32u, 3u, false)};
    auto sf = std::make_unique<svpp::ir::IrExpr>();
    sf->cached_width = 1u;
    svpp::ir::SysFuncIrExpr sfn;
    sfn.kind = svpp::ir::SysFuncKind::kSeqTriggered;
    sfn.args.push_back(std::move(arg0));
    sf->node = std::move(sfn);

    svpp::ir::IrLvalue lv;
    lv.width = 1u;
    lv.target = svpp::ir::LocalLval{.slot = 0u, .width = 1u};
    auto asn = std::make_unique<svpp::ir::IrStmt>();
    asn->node = svpp::ir::AssignIrStmt{.lhs = std::move(lv), .rhs = std::move(sf)};

    svpp::ir::SimProcess pr;
    pr.id = ProcessId(0);
    pr.kind = svpp::ir::SimProcessKind::kInitial;
    pr.body = std::move(asn);
    d.processes.push_back(std::move(pr));
  }

  // ConstraintClassIR holding shared immutable ConstraintExpr DAG nodes with FileId = 1.
  auto orig_leaf = std::make_shared<svpp::ir::ConstraintExpr>(svpp::ir::ConstraintExpr{
      .node = svpp::ir::CVarRefExpr{.name = "x", .width = 8u, .is_signed = false},
      .loc = svpp::SourceLoc{.file = 1u, .line = 20u, .column = 3u},
  });
  auto orig_rhs = std::make_shared<svpp::ir::ConstraintExpr>(svpp::ir::ConstraintExpr{
      .node = svpp::ir::CConstExpr{.value = Logic4::FromU64(8u, 7u, false)},
      .loc = svpp::SourceLoc{.file = 1u, .line = 20u, .column = 7u},
  });
  auto orig_bin = std::make_shared<svpp::ir::ConstraintExpr>(svpp::ir::ConstraintExpr{
      .node =
          svpp::ir::CBinaryExpr{.op = svpp::ir::CBinaryOp::kLt, .lhs = orig_leaf, .rhs = orig_rhs},
      .loc = svpp::SourceLoc{.file = 1u, .line = 20u, .column = 5u},
  });
  svpp::ir::ConstraintBlockIR blk;
  blk.name = "c_bound";
  blk.loc = svpp::SourceLoc{.file = 1u, .line = 19u, .column = 1u};
  blk.items.push_back(svpp::ir::ConstraintItem{
      .node = svpp::ir::ConstraintExprItem{.expr = orig_bin},
      .loc = svpp::SourceLoc{.file = 1u, .line = 20u, .column = 3u},
  });
  svpp::ir::ConstraintClassIR cc;
  cc.class_id = svpp::ClassId(0);
  cc.name = "Pkt";
  cc.constraints.push_back(std::move(blk));
  d.constraint_classes.push_back(std::move(cc));

  svpp::ir::IdRelocationTable reloc;
  reloc.file_offset = 10u;
  reloc.assertion_offset = 42u;
  svpp::ir::RemapSimDesignIds(d, reloc);

  // Verify kSeqTriggered assertion_id relocated from 3 -> 45.
  const auto& asn = std::get<svpp::ir::AssignIrStmt>(d.processes[0].body->node);
  const auto& sfn = std::get<svpp::ir::SysFuncIrExpr>(asn.rhs->node);
  ASSERT_EQ(sfn.args.size(), 1u);
  const auto* c_id = std::get_if<svpp::ir::ConstExpr>(&sfn.args[0]->node);
  ASSERT_NE(c_id, nullptr);
  EXPECT_EQ(c_id->value.ToU64(), std::optional<uint64_t>(45u));

  // Verify ConstraintExpr::loc relocated (1 -> 11) without mutating shared original nodes.
  const auto& rem_item =
      std::get<svpp::ir::ConstraintExprItem>(d.constraint_classes[0].constraints[0].items[0].node);
  ASSERT_NE(rem_item.expr, nullptr);
  EXPECT_EQ(rem_item.expr->loc.file, 11u);
  const auto& rem_bin = std::get<svpp::ir::CBinaryExpr>(rem_item.expr->node);
  EXPECT_EQ(rem_bin.lhs->loc.file, 11u);
  EXPECT_EQ(rem_bin.rhs->loc.file, 11u);
  EXPECT_EQ(orig_bin->loc.file, 1u);
  EXPECT_EQ(orig_leaf->loc.file, 1u);
}

// =============================================================================
// 12. Linker: Global/Package/`$unit` Arrays, MergeNet resolution_fn, `$unit`
//     Scope/Covergroup/DPI Export Isolation, and Fail-Closed Top Port / Param
// =============================================================================

TEST(SvppIrCacheGlsGateSwitchTest,
     LinkPrimaryAndOverlayArraysResolutionFnUnitIsolationAndFailClosed) {
  auto make_sig = [](SignalId id, ScopeId sc, std::string name, std::string path, uint32_t w,
                     bool is_port = false, bool is_in = false, bool is_io = false) {
    svpp::ir::SimSignal s;
    s.id = id;
    s.scope = sc;
    s.name = std::move(name);
    s.full_path = std::move(path);
    s.width = w;
    s.msb = static_cast<int32_t>(w - 1u);
    s.is_port = is_port;
    s.is_input_port = is_in;
    s.is_inout = is_io;
    s.init_val = Logic4::Zero(w, false);
    return s;
  };
  auto make_arr = [](ArrayId id, ScopeId sc, std::string name, std::string path, uint32_t ew,
                     uint32_t cnt, uint64_t init_v) {
    svpp::ir::SimArray a;
    a.id = id;
    a.scope = sc;
    a.name = std::move(name);
    a.full_path = std::move(path);
    a.elem_width = ew;
    a.elem_signed = false;
    a.elem_four_state = true;
    a.total_elems = cnt;
    a.dims.push_back(
        svpp::ir::ArrayDimInfo{.left = 0, .right = static_cast<int32_t>(cnt - 1u), .count = cnt});
    a.elem_init = Logic4::FromU64(ew, init_v, false);
    return a;
  };

  // --- Subcase 1: Shared pkg:: array dedup + $unit:: array isolation + incompatible rejection ---
  {
    svpp::ir::SimDesign prim;
    svpp::ir::SimScope root{
        .id = ScopeId(0), .name = "arr_dut", .full_path = "arr_dut", .module_name = "arr_dut"};
    root.signals = {SignalId(0)};
    root.arrays = {ArrayId(2)};
    prim.scopes.push_back(std::move(root));
    prim.signals.push_back(make_sig(SignalId(0), ScopeId(0), "p_out", "arr_dut.p_out", 8u, true));
    // Array 0: shared_pkg::lut (global pkg), Array 1: $unit::priv_arr (global unit), Array 2:
    // instance-local.
    prim.arrays.push_back(
        make_arr(ArrayId(0), ScopeId::Invalid(), "lut", "shared_pkg::lut", 8u, 4u, 0x11u));
    prim.arrays.push_back(
        make_arr(ArrayId(1), ScopeId::Invalid(), "priv_arr", "$unit::priv_arr", 8u, 2u, 0x22u));
    prim.arrays.push_back(
        make_arr(ArrayId(2), ScopeId(0), "local_mem", "arr_dut.local_mem", 8u, 2u, 0x33u));

    // Duplicate pkg array is_var_init (must be skipped when deduped against TB!).
    {
      auto alv = std::make_unique<svpp::ir::ArrayLval>();
      alv->array = ArrayId(0);
      auto idx0 = std::make_unique<svpp::ir::IrExpr>();
      idx0->node = svpp::ir::ConstExpr{.value = Logic4::FromU64(32u, 0u, false)};
      alv->indices.push_back(std::move(idx0));
      svpp::ir::IrLvalue lv;
      lv.width = 8u;
      lv.target = std::move(alv);
      auto val = std::make_unique<svpp::ir::IrExpr>();
      val->node = svpp::ir::ConstExpr{.value = Logic4::FromU64(8u, 0xEEu, false)};
      auto st = std::make_unique<svpp::ir::IrStmt>();
      st->node = svpp::ir::AssignIrStmt{.lhs = std::move(lv), .rhs = std::move(val)};
      svpp::ir::SimProcess pr;
      pr.id = ProcessId(0);
      pr.scope = ScopeId::Invalid();
      pr.kind = svpp::ir::SimProcessKind::kInitial;
      pr.is_var_init = true;
      pr.body = std::move(st);
      prim.processes.push_back(std::move(pr));
    }
    prim.RebuildPathIndices();

    // Compatible TB with 2 instances + shared_pkg::lut + $unit::priv_arr.
    svpp::ir::SimDesign tb;
    svpp::ir::SimScope sc_tb{
        .id = ScopeId(0), .name = "tb", .full_path = "tb", .module_name = "tb"};
    sc_tb.children = {ScopeId(1), ScopeId(2)};
    svpp::ir::SimScope sc_d0{.id = ScopeId(1),
                             .parent = ScopeId(0),
                             .name = "u0",
                             .full_path = "tb.u0",
                             .module_name = "arr_dut"};
    sc_d0.signals = {SignalId(0)};
    svpp::ir::SimScope sc_d1{.id = ScopeId(2),
                             .parent = ScopeId(0),
                             .name = "u1",
                             .full_path = "tb.u1",
                             .module_name = "arr_dut"};
    sc_d1.signals = {SignalId(1)};
    tb.scopes = {std::move(sc_tb), std::move(sc_d0), std::move(sc_d1)};
    tb.signals.push_back(make_sig(SignalId(0), ScopeId(1), "p_out", "tb.u0.p_out", 8u, true));
    tb.signals.push_back(make_sig(SignalId(1), ScopeId(2), "p_out", "tb.u1.p_out", 8u, true));
    tb.arrays.push_back(
        make_arr(ArrayId(0), ScopeId::Invalid(), "lut", "shared_pkg::lut", 8u, 4u, 0x99u));
    tb.arrays.push_back(
        make_arr(ArrayId(1), ScopeId::Invalid(), "priv_arr", "$unit::priv_arr", 8u, 2u, 0x44u));
    tb.RebuildPathIndices();

    auto linked = svpp::ir::LinkPrimaryAndOverlay(
        prim, std::move(tb), svpp::ir::LinkSplitOptions{.primary_top_module = "arr_dut"});
    ASSERT_TRUE(linked.has_value()) << linked.error().Format();
    EXPECT_EQ(linked->mounted_instances, 2u);
    EXPECT_GE(linked->deduped_pkg_syms, 1u);
    // Expected 5 dense arrays: TB shared_pkg::lut (0), TB $unit::priv_arr (1),
    // Primary $unit_primary::priv_arr (2), tb.u0.local_mem (3), tb.u1.local_mem (4).
    ASSERT_EQ(linked->design.arrays.size(), 5u);
    for (uint32_t i = 0; i < 5u; ++i) {
      EXPECT_EQ(linked->design.arrays[i].id, ArrayId(i));
    }
    EXPECT_EQ(linked->design.FindArray("shared_pkg::lut"), std::optional<ArrayId>(ArrayId(0)));
    EXPECT_EQ(linked->design.FindArray("$unit::priv_arr"), std::optional<ArrayId>(ArrayId(1)));
    EXPECT_EQ(linked->design.FindArray("$unit_primary::priv_arr"),
              std::optional<ArrayId>(ArrayId(2)));
    EXPECT_TRUE(linked->design.FindArray("tb.u0.local_mem").has_value());
    EXPECT_TRUE(linked->design.FindArray("tb.u1.local_mem").has_value());
    EXPECT_NE(*linked->design.FindArray("tb.u0.local_mem"),
              *linked->design.FindArray("tb.u1.local_mem"));
    // Primary's duplicate pkg array is_var_init process must have been dropped.
    EXPECT_TRUE(linked->design.processes.empty());

    // Incompatible shared_pkg::lut (elem_width 16 != 8) must fail with kElaboration.
    svpp::ir::SimDesign bad_tb;
    svpp::ir::SimScope bsc{
        .id = ScopeId(0), .name = "u0", .full_path = "u0", .module_name = "arr_dut"};
    bsc.signals = {SignalId(0)};
    bad_tb.scopes.push_back(std::move(bsc));
    bad_tb.signals.push_back(make_sig(SignalId(0), ScopeId(0), "p_out", "u0.p_out", 8u, true));
    bad_tb.arrays.push_back(
        make_arr(ArrayId(0), ScopeId::Invalid(), "lut", "shared_pkg::lut", 16u, 4u, 0u));
    bad_tb.RebuildPathIndices();
    auto err = svpp::ir::LinkPrimaryAndOverlay(
        prim, std::move(bad_tb), svpp::ir::LinkSplitOptions{.primary_top_module = "arr_dut"});
    ASSERT_FALSE(err.has_value());
    EXPECT_EQ(err.error().code, ErrorCode::kElaboration);
  }

  // --- Subcase 2: MergeNet remaps both global and instance-local `resolution_fn` ---
  {
    svpp::ir::SimDesign prim;
    svpp::ir::SimScope root{
        .id = ScopeId(0), .name = "udn_dut", .full_path = "udn_dut", .module_name = "udn_dut"};
    root.signals = {SignalId(0), SignalId(1)};
    prim.scopes.push_back(std::move(root));
    auto s_pkg_io =
        make_sig(SignalId(0), ScopeId(0), "io_pkg", "udn_dut.io_pkg", 8u, true, false, true);
    s_pkg_io.net_kind = NetKind::kWire;
    s_pkg_io.is_user_nettype = true;
    s_pkg_io.backing_net = NetId(0);
    auto s_loc_io =
        make_sig(SignalId(1), ScopeId(0), "io_loc", "udn_dut.io_loc", 8u, true, false, true);
    s_loc_io.net_kind = NetKind::kWire;
    s_loc_io.is_user_nettype = true;
    s_loc_io.backing_net = NetId(1);
    prim.signals.push_back(std::move(s_pkg_io));
    prim.signals.push_back(std::move(s_loc_io));

    // Primary subprogram 0 = package resolver; subprogram 1 = instance-local resolver.
    prim.subprograms.push_back(
        svpp::ir::SimSubprogram{.id = 0u, .full_path = "udn_pkg::resolve_fn"});
    prim.subprograms.push_back(svpp::ir::SimSubprogram{
        .id = 1u, .full_path = "udn_dut.local_resolve", .owner_scope = ScopeId(0)});
    prim.nets.push_back(svpp::ir::SimNet{.id = NetId(0),
                                         .signal = SignalId(0),
                                         .kind = NetKind::kWire,
                                         .width = 8u,
                                         .resolution_fn = 0u});
    prim.nets.push_back(svpp::ir::SimNet{.id = NetId(1),
                                         .signal = SignalId(1),
                                         .kind = NetKind::kWire,
                                         .width = 8u,
                                         .resolution_fn = 1u});
    prim.RebuildPathIndices();

    svpp::ir::SimDesign tb;
    svpp::ir::SimScope sc_tb{
        .id = ScopeId(0), .name = "tb", .full_path = "tb", .module_name = "tb"};
    sc_tb.children = {ScopeId(1)};
    sc_tb.signals = {SignalId(0), SignalId(1)};
    svpp::ir::SimScope sc_st{.id = ScopeId(1),
                             .parent = ScopeId(0),
                             .name = "u_udn",
                             .full_path = "tb.u_udn",
                             .module_name = "udn_dut"};
    sc_st.signal_aliases = {0u, 1u};
    tb.scopes = {std::move(sc_tb), std::move(sc_st)};

    // TB already has 2 unrelated subprograms (0, 1) so primary subprograms shift to 2 and 3!
    tb.subprograms.push_back(svpp::ir::SimSubprogram{.id = 0u, .full_path = "tb.helper0"});
    tb.subprograms.push_back(svpp::ir::SimSubprogram{.id = 1u, .full_path = "tb.helper1"});

    auto tb_w0 = make_sig(SignalId(0), ScopeId(0), "w_pkg", "tb.w_pkg", 8u);
    tb_w0.net_kind = NetKind::kWire;
    tb_w0.backing_net = NetId(0);
    auto tb_w1 = make_sig(SignalId(1), ScopeId(0), "w_loc", "tb.w_loc", 8u);
    tb_w1.net_kind = NetKind::kWire;
    tb_w1.backing_net = NetId(1);
    tb.signals.push_back(std::move(tb_w0));
    tb.signals.push_back(std::move(tb_w1));
    tb.signal_aliases.push_back(svpp::ir::SimSignalAlias{.scope = ScopeId(1),
                                                         .name = "io_pkg",
                                                         .full_path = "tb.u_udn.io_pkg",
                                                         .target = SignalId(0),
                                                         .net_kind = NetKind::kWire,
                                                         .is_port = true,
                                                         .is_inout = true});
    tb.signal_aliases.push_back(svpp::ir::SimSignalAlias{.scope = ScopeId(1),
                                                         .name = "io_loc",
                                                         .full_path = "tb.u_udn.io_loc",
                                                         .target = SignalId(1),
                                                         .net_kind = NetKind::kWire,
                                                         .is_port = true,
                                                         .is_inout = true});
    tb.nets.push_back(svpp::ir::SimNet{
        .id = NetId(0), .signal = SignalId(0), .kind = NetKind::kWire, .width = 8u});
    tb.nets.push_back(svpp::ir::SimNet{
        .id = NetId(1), .signal = SignalId(1), .kind = NetKind::kWire, .width = 8u});
    tb.RebuildPathIndices();

    auto linked = svpp::ir::LinkPrimaryAndOverlay(
        prim, std::move(tb), svpp::ir::LinkSplitOptions{.primary_top_module = "udn_dut"});
    ASSERT_TRUE(linked.has_value()) << linked.error().Format();
    EXPECT_EQ(linked->merged_inout_nets, 2u);
    ASSERT_TRUE(linked->design.nets[0].resolution_fn.has_value());
    ASSERT_TRUE(linked->design.nets[1].resolution_fn.has_value());
    EXPECT_EQ(*linked->design.nets[0].resolution_fn, 2u);
    EXPECT_EQ(*linked->design.nets[1].resolution_fn, 3u);
    EXPECT_EQ(linked->design.subprograms[*linked->design.nets[0].resolution_fn].full_path,
              "udn_pkg::resolve_fn");
    EXPECT_EQ(linked->design.subprograms[*linked->design.nets[1].resolution_fn].full_path,
              "tb.u_udn.local_resolve");
  }

  // --- Subcase 3: -mfcu `$unit` scope & covergroup isolation + global/inst `SimDpiExport` ---
  {
    svpp::ir::SimDesign prim;
    svpp::ir::SimScope sc_u{.id = ScopeId(0), .name = "$unit", .full_path = "$unit"};
    svpp::ir::SimScope sc_d{
        .id = ScopeId(1), .name = "dpi_dut", .full_path = "dpi_dut", .module_name = "dpi_dut"};
    sc_d.signals = {SignalId(0)};
    prim.scopes = {std::move(sc_u), std::move(sc_d)};
    prim.signals.push_back(make_sig(SignalId(0), ScopeId(1), "p", "dpi_dut.p", 8u, true));
    prim.covergroups.push_back(
        svpp::ir::SimCovergroup{.id = 0u, .name = "$unit::unit_cg", .owner_scope = ScopeId(0)});
    prim.covergroup_by_name["$unit::unit_cg"] = 0u;
    prim.subprograms.push_back(svpp::ir::SimSubprogram{
        .id = 0u, .full_path = "shared_pkg::shared_sv_fn", .owner_scope = ScopeId::Invalid()});
    prim.subprograms.push_back(svpp::ir::SimSubprogram{
        .id = 1u, .full_path = "prim_pkg::pkg_sv_fn", .owner_scope = ScopeId::Invalid()});
    prim.subprograms.push_back(svpp::ir::SimSubprogram{
        .id = 2u, .full_path = "dpi_dut.inst_sv_fn", .owner_scope = ScopeId(1)});
    prim.dpi_exports.push_back(svpp::ir::SimDpiExport{.c_name = "shared_c_fn",
                                                      .sv_name = "shared_sv_fn",
                                                      .subprogram_id = 0u,
                                                      .scope = ScopeId::Invalid()});
    prim.dpi_exports.push_back(svpp::ir::SimDpiExport{.c_name = "pkg_c_fn",
                                                      .sv_name = "pkg_sv_fn",
                                                      .subprogram_id = 1u,
                                                      .scope = ScopeId::Invalid()});
    prim.dpi_exports.push_back(svpp::ir::SimDpiExport{
        .c_name = "inst_c_fn", .sv_name = "inst_sv_fn", .subprogram_id = 2u, .scope = ScopeId(1)});
    prim.RebuildPathIndices();

    svpp::ir::SimDesign tb;
    svpp::ir::SimScope tb_u{.id = ScopeId(0), .name = "$unit", .full_path = "$unit"};
    svpp::ir::SimScope tb_top{
        .id = ScopeId(1), .name = "tb", .full_path = "tb", .module_name = "tb"};
    tb_top.children = {ScopeId(2), ScopeId(3)};
    svpp::ir::SimScope tb_d0{.id = ScopeId(2),
                             .parent = ScopeId(1),
                             .name = "u0",
                             .full_path = "tb.u0",
                             .module_name = "dpi_dut"};
    tb_d0.signals = {SignalId(0)};
    svpp::ir::SimScope tb_d1{.id = ScopeId(3),
                             .parent = ScopeId(1),
                             .name = "u1",
                             .full_path = "tb.u1",
                             .module_name = "dpi_dut"};
    tb_d1.signals = {SignalId(1)};
    tb.scopes = {std::move(tb_u), std::move(tb_top), std::move(tb_d0), std::move(tb_d1)};
    tb.signals.push_back(make_sig(SignalId(0), ScopeId(2), "p", "tb.u0.p", 8u, true));
    tb.signals.push_back(make_sig(SignalId(1), ScopeId(3), "p", "tb.u1.p", 8u, true));
    tb.covergroups.push_back(
        svpp::ir::SimCovergroup{.id = 0u, .name = "$unit::unit_cg", .owner_scope = ScopeId(0)});
    tb.covergroup_by_name["$unit::unit_cg"] = 0u;
    tb.subprograms.push_back(svpp::ir::SimSubprogram{
        .id = 0u, .full_path = "shared_pkg::shared_sv_fn", .owner_scope = ScopeId::Invalid()});
    tb.dpi_exports.push_back(svpp::ir::SimDpiExport{.c_name = "shared_c_fn",
                                                    .sv_name = "shared_sv_fn",
                                                    .subprogram_id = 0u,
                                                    .scope = ScopeId::Invalid()});
    tb.RebuildPathIndices();

    auto linked = svpp::ir::LinkPrimaryAndOverlay(
        prim, std::move(tb), svpp::ir::LinkSplitOptions{.primary_top_module = "dpi_dut"});
    ASSERT_TRUE(linked.has_value()) << linked.error().Format();
    EXPECT_EQ(linked->mounted_instances, 2u);

    // `$unit` scope & covergroup must be isolated, not merged/deduplicated.
    const auto tb_unit_sc = linked->design.FindScope("$unit");
    const auto prim_unit_sc = linked->design.FindScope("$unit_primary");
    ASSERT_TRUE(tb_unit_sc.has_value());
    ASSERT_TRUE(prim_unit_sc.has_value());
    EXPECT_NE(*tb_unit_sc, *prim_unit_sc);
    EXPECT_EQ(linked->design.scopes[prim_unit_sc->Index()].name, "$unit_primary");
    ASSERT_TRUE(linked->design.covergroup_by_name.contains("$unit::unit_cg"));
    ASSERT_TRUE(linked->design.covergroup_by_name.contains("$unit_primary::unit_cg"));
    const uint32_t tb_cg_id = linked->design.covergroup_by_name.at("$unit::unit_cg");
    const uint32_t prim_cg_id = linked->design.covergroup_by_name.at("$unit_primary::unit_cg");
    EXPECT_NE(tb_cg_id, prim_cg_id);
    EXPECT_EQ(linked->design.covergroups[prim_cg_id].owner_scope, *prim_unit_sc);

    // Global DPI exports emitted once (shared deduped, primary-only emitted once);
    // instance-local DPI export emitted once per mounted instance (2 total).
    uint32_t shared_cnt = 0u, pkg_cnt = 0u, inst_cnt = 0u;
    std::vector<ScopeId> inst_export_scopes;
    for (const auto& ex : linked->design.dpi_exports) {
      if (ex.c_name == "shared_c_fn")
        ++shared_cnt;
      else if (ex.c_name == "pkg_c_fn")
        ++pkg_cnt;
      else if (ex.c_name == "inst_c_fn") {
        ++inst_cnt;
        inst_export_scopes.push_back(ex.scope);
      }
    }
    EXPECT_EQ(shared_cnt, 1u);
    EXPECT_EQ(pkg_cnt, 1u);
    EXPECT_EQ(inst_cnt, 2u);
    ASSERT_EQ(inst_export_scopes.size(), 2u);
    EXPECT_NE(inst_export_scopes[0], inst_export_scopes[1]);
  }

  // --- Subcase 4: Fail-closed on unmatched top-level port & primary_resolved_params mismatch ---
  {
    svpp::ir::SimDesign prim;
    svpp::ir::SimScope root{
        .id = ScopeId(0), .name = "p_dut", .full_path = "p_dut", .module_name = "p_dut"};
    root.signals = {SignalId(0), SignalId(1)};
    prim.scopes.push_back(std::move(root));
    prim.signals.push_back(make_sig(SignalId(0), ScopeId(0), "clk", "p_dut.clk", 1u, true, true));
    prim.signals.push_back(
        make_sig(SignalId(1), ScopeId(0), "io_miss", "p_dut.io_miss", 8u, true, false, true));
    prim.RebuildPathIndices();

    // Stub omits `io_miss` (simulating a dropped/unmatched sliced inout port).
    svpp::ir::SimDesign tb_miss;
    svpp::ir::SimScope sc_st{
        .id = ScopeId(0), .name = "u_p", .full_path = "u_p", .module_name = "p_dut"};
    sc_st.signals = {SignalId(0)};
    tb_miss.scopes.push_back(std::move(sc_st));
    tb_miss.signals.push_back(make_sig(SignalId(0), ScopeId(0), "clk", "u_p.clk", 1u, true, true));
    tb_miss.RebuildPathIndices();

    auto err_port = svpp::ir::LinkPrimaryAndOverlay(
        prim, std::move(tb_miss), svpp::ir::LinkSplitOptions{.primary_top_module = "p_dut"});
    ASSERT_FALSE(err_port.has_value());
    EXPECT_EQ(err_port.error().code, ErrorCode::kElaboration);
    EXPECT_NE(err_port.error().message.find("io_miss"), std::string::npos)
        << err_port.error().message;

    // Stub matches all ports, but `primary_resolved_params` detects parameter override mismatch
    // even when `primary_dut` root scope has no `localparams`.
    auto make_param_tb = [&](int32_t width_val) {
      svpp::ir::SimDesign tb;
      svpp::ir::SimScope st{
          .id = ScopeId(0), .name = "u_p", .full_path = "u_p", .module_name = "p_dut"};
      st.signals = {SignalId(0), SignalId(1)};
      st.localparams.emplace_back("WIDTH",
                                  Logic4::FromU64(32u, static_cast<uint64_t>(width_val), true));
      tb.scopes.push_back(std::move(st));
      tb.signals.push_back(make_sig(SignalId(0), ScopeId(0), "clk", "u_p.clk", 1u, true, true));
      tb.signals.push_back(
          make_sig(SignalId(1), ScopeId(0), "io_miss", "u_p.io_miss", 8u, true, false, true));
      tb.RebuildPathIndices();
      return tb;
    };

    svpp::ir::LinkSplitOptions opts_param;
    opts_param.primary_top_module = "p_dut";
    opts_param.primary_resolved_params["WIDTH"] = "8";
    auto err_param = svpp::ir::LinkPrimaryAndOverlay(prim, make_param_tb(16), opts_param);
    ASSERT_FALSE(err_param.has_value());
    EXPECT_EQ(err_param.error().code, ErrorCode::kElaboration);
    EXPECT_NE(err_param.error().message.find("WIDTH"), std::string::npos)
        << err_param.error().message;

    auto ok_param = svpp::ir::LinkPrimaryAndOverlay(prim, make_param_tb(8), opts_param);
    ASSERT_TRUE(ok_param.has_value()) << ok_param.error().Format();
  }

  // --- Subcase 5: Mixed is_var_init splitting + bare-name $unit class & class-owned covergroup ---
  {
    svpp::ir::SimDesign prim;
    svpp::ir::SimScope root{
        .id = ScopeId(0), .name = "mix_dut", .full_path = "mix_dut", .module_name = "mix_dut"};
    root.signals = {SignalId(0)};
    prim.scopes.push_back(std::move(root));
    prim.signals.push_back(make_sig(SignalId(0), ScopeId(0), "a", "mix_dut.a", 8u, true, true));
    prim.signals.push_back(make_sig(SignalId(1), ScopeId::Invalid(), "g", "shared_pkg::g", 8u));
    prim.arrays.push_back(svpp::ir::SimArray{.id = ArrayId(0),
                                             .scope = ScopeId::Invalid(),
                                             .name = "u_arr",
                                             .full_path = "$unit::u_arr",
                                             .elem_width = 8u,
                                             .dims = {{.left = 0, .right = 1}},
                                             .total_elems = 2u});
    // Single combined is_var_init on primary_root_id writing deduped pkg scalar + $unit array +
    // inst sig.
    svpp::ir::BlockIrStmt blk;
    blk.stmts.push_back(std::make_unique<svpp::ir::IrStmt>(svpp::ir::IrStmt{
        .node =
            svpp::ir::AssignIrStmt{
                .non_blocking = false,
                .lhs = svpp::ir::IrLvalue{.target = svpp::ir::SignalLval{.signal = SignalId(1)},
                                          .width = 8u},
                .rhs = std::make_unique<svpp::ir::IrExpr>(svpp::ir::IrExpr{
                    .node = svpp::ir::ConstExpr{.value = Logic4::FromU64(8u, 0x11u)}})},
    }));
    blk.stmts.push_back(std::make_unique<svpp::ir::IrStmt>(svpp::ir::IrStmt{
        .node = svpp::ir::AssignIrStmt{
            .non_blocking = false,
            .lhs = svpp::ir::IrLvalue{
                .target = std::make_unique<svpp::ir::ArrayLval>(svpp::ir::ArrayLval{
                    .array = ArrayId(0),
                    .indices = []() {
                      std::vector<svpp::ir::IrExprPtr> v;
                      v.push_back(std::make_unique<svpp::ir::IrExpr>(svpp::ir::IrExpr{
                          .node = svpp::ir::ConstExpr{.value = Logic4::FromU64(32u, 0u)}}));
                      return v;
                    }()}),
                .width = 8u},
            .rhs = std::make_unique<svpp::ir::IrExpr>(svpp::ir::IrExpr{
                .node = svpp::ir::ConstExpr{.value = Logic4::FromU64(8u, 0x22u)}})},
    }));
    blk.stmts.push_back(std::make_unique<svpp::ir::IrStmt>(svpp::ir::IrStmt{
        .node =
            svpp::ir::AssignIrStmt{
                .non_blocking = false,
                .lhs = svpp::ir::IrLvalue{.target = svpp::ir::SignalLval{.signal = SignalId(0)},
                                          .width = 8u},
                .rhs = std::make_unique<svpp::ir::IrExpr>(svpp::ir::IrExpr{
                    .node = svpp::ir::ConstExpr{.value = Logic4::FromU64(8u, 0x33u)}})},
    }));
    prim.processes.push_back(svpp::ir::SimProcess{
        .id = ProcessId(0),
        .scope = ScopeId(0),
        .kind = svpp::ir::SimProcessKind::kInitial,
        .is_var_init = true,
        .body = std::make_unique<svpp::ir::IrStmt>(svpp::ir::IrStmt{.node = std::move(blk)}),
        .write_signals = {SignalId(1), SignalId(0)},
    });
    // Bare-name $unit class (keyed in class_by_name as "$unit::helper") + class-owned bare
    // covergroup.
    prim.classes.push_back(svpp::ir::SimClassDef{.id = sv::ClassId(0), .name = "helper"});
    prim.class_by_name["helper"] = sv::ClassId(0);
    prim.class_by_name["$unit::helper"] = sv::ClassId(0);
    prim.covergroups.push_back(svpp::ir::SimCovergroup{
        .id = 0u, .name = "cg", .owner_scope = ScopeId::Invalid(), .owner_class = sv::ClassId(0)});
    prim.covergroup_by_name["cg"] = 0u;
    prim.RebuildPathIndices();

    svpp::ir::SimDesign tb;
    svpp::ir::SimScope sc_tb{
        .id = ScopeId(0), .name = "tb", .full_path = "tb", .module_name = "tb"};
    sc_tb.children = {ScopeId(1), ScopeId(2)};
    svpp::ir::SimScope sc_u0{.id = ScopeId(1),
                             .parent = ScopeId(0),
                             .name = "u0",
                             .full_path = "tb.u0",
                             .module_name = "mix_dut"};
    sc_u0.signals = {SignalId(0)};
    svpp::ir::SimScope sc_u1{.id = ScopeId(2),
                             .parent = ScopeId(0),
                             .name = "u1",
                             .full_path = "tb.u1",
                             .module_name = "mix_dut"};
    sc_u1.signals = {SignalId(1)};
    tb.scopes.push_back(std::move(sc_tb));
    tb.scopes.push_back(std::move(sc_u0));
    tb.scopes.push_back(std::move(sc_u1));
    tb.signals.push_back(make_sig(SignalId(0), ScopeId(1), "a", "tb.u0.a", 8u, true, true));
    tb.signals.push_back(make_sig(SignalId(1), ScopeId(2), "a", "tb.u1.a", 8u, true, true));
    tb.signals.push_back(make_sig(SignalId(2), ScopeId::Invalid(), "g", "shared_pkg::g", 8u));
    tb.classes.push_back(svpp::ir::SimClassDef{.id = sv::ClassId(0), .name = "helper"});
    tb.class_by_name["helper"] = sv::ClassId(0);
    tb.class_by_name["$unit::helper"] = sv::ClassId(0);
    tb.covergroups.push_back(svpp::ir::SimCovergroup{
        .id = 0u, .name = "cg", .owner_scope = ScopeId::Invalid(), .owner_class = sv::ClassId(0)});
    tb.covergroup_by_name["cg"] = 0u;
    tb.RebuildPathIndices();

    auto linked = svpp::ir::LinkPrimaryAndOverlay(
        prim, std::move(tb), svpp::ir::LinkSplitOptions{.primary_top_module = "mix_dut"});
    ASSERT_TRUE(linked.has_value()) << linked.error().Format();
    // Both $unit classes and their class-owned covergroups must remain distinct (no collision).
    EXPECT_EQ(linked->design.classes.size(), 2u);
    EXPECT_EQ(linked->design.covergroups.size(), 2u);
    // Deduped pkg scalar init dropped; $unit array init hoisted ONCE; inst init runs per instance
    // (2x).
    uint32_t unit_arr_inits = 0u, pkg_sig_inits = 0u, inst_sig_inits = 0u;
    const auto pkg_sid = linked->design.FindSignal("shared_pkg::g");
    const auto unit_aid = linked->design.FindArray("$unit_primary::u_arr");
    ASSERT_TRUE(pkg_sid.has_value());
    ASSERT_TRUE(unit_aid.has_value());
    for (const auto& proc : linked->design.processes) {
      if (!proc.is_var_init || !proc.body)
        continue;
      if (const auto* b = std::get_if<svpp::ir::BlockIrStmt>(&proc.body->node)) {
        for (const auto& st : b->stmts) {
          if (const auto* a = std::get_if<svpp::ir::AssignIrStmt>(&st->node)) {
            if (const auto* sl = std::get_if<svpp::ir::SignalLval>(&a->lhs.target)) {
              if (sl->signal == *pkg_sid)
                ++pkg_sig_inits;
              else
                ++inst_sig_inits;
            } else if (const auto* al =
                           std::get_if<std::unique_ptr<svpp::ir::ArrayLval>>(&a->lhs.target)) {
              if (*al && (*al)->array == *unit_aid)
                ++unit_arr_inits;
            }
          }
        }
      }
    }
    EXPECT_EQ(pkg_sig_inits, 0u);
    EXPECT_EQ(unit_arr_inits, 1u);
    EXPECT_EQ(inst_sig_inits, 2u);
  }
}

TEST(SvppIrCacheGlsGateSwitchTest, LinkModulePartitionsMultiSpecTemplatesWorPkgUnitAndDeterminism) {
  auto make_sig = [](SignalId id, ScopeId sc, std::string name, std::string path, uint32_t w,
                     uint64_t init = 0u, bool is_port = false, bool is_in = false,
                     bool is_io = false) {
    svpp::ir::SimSignal s;
    s.id = id;
    s.scope = sc;
    s.name = std::move(name);
    s.full_path = std::move(path);
    s.width = w;
    s.msb = static_cast<int32_t>(w - 1u);
    s.is_port = is_port;
    s.is_input_port = is_in;
    s.is_inout = is_io;
    s.init_val = Logic4::FromU64(w, init, false);
    return s;
  };
  auto make_const = [](uint32_t w, uint64_t v) {
    auto e = std::make_unique<svpp::ir::IrExpr>();
    e->cached_width = w;
    e->node = svpp::ir::ConstExpr{.value = Logic4::FromU64(w, v, false)};
    return e;
  };
  auto make_sig_rd = [](SignalId id, uint32_t w) {
    auto e = std::make_unique<svpp::ir::IrExpr>();
    e->cached_width = w;
    e->node = svpp::ir::SignalReadExpr{.signal = id};
    return e;
  };
  auto make_assign = [](SignalId dst, uint32_t w, svpp::ir::IrExprPtr rhs) {
    auto st = std::make_unique<svpp::ir::IrStmt>();
    st->node = svpp::ir::AssignIrStmt{
        .non_blocking = false,
        .lhs = svpp::ir::IrLvalue{.target = svpp::ir::SignalLval{.signal = dst}, .width = w},
        .rhs = std::move(rhs)};
    return st;
  };
  auto make_delay = [](uint64_t d) {
    auto e = std::make_unique<svpp::ir::IrExpr>();
    e->cached_width = 32u;
    e->node = svpp::ir::ConstExpr{.value = Logic4::FromU64(32u, d, false)};
    auto st = std::make_unique<svpp::ir::IrStmt>();
    st->node = svpp::ir::DelayIrStmt{.delay = std::move(e), .body = nullptr};
    return st;
  };
  auto make_str = [](std::string text) {
    auto e = std::make_unique<svpp::ir::IrExpr>();
    e->node = svpp::ir::StringConstExpr{.value = std::move(text)};
    return e;
  };
  auto make_display = [&](std::string fmt_str, std::vector<svpp::ir::IrExprPtr> args) {
    svpp::ir::DisplayIrStmt dstmt{.kind = svpp::ir::DisplayKind::kDisplay};
    dstmt.args.push_back(make_str(std::move(fmt_str)));
    for (auto& a : args) {
      dstmt.args.push_back(std::move(a));
    }
    auto st = std::make_unique<svpp::ir::IrStmt>();
    st->node = std::move(dstmt);
    return st;
  };
  auto make_finish = []() {
    auto st = std::make_unique<svpp::ir::IrStmt>();
    st->node = svpp::ir::FinishIrStmt{};
    return st;
  };

  // --- Case 1: Multiple parameter specializations of the SAME module (`tile #(.W(8)) u0, u2` +
  // `tile #(.W(16)) u1`) ---
  {
    auto make_tile_part = [&](uint32_t w, uint64_t add_k) {
      svpp::ir::SimDesign d;
      d.timescale = {.unit_exp = -9, .precision_exp = -9};
      svpp::ir::SimScope root{
          .id = ScopeId(0), .name = "tile", .full_path = "tile", .module_name = "tile"};
      root.signals = {SignalId(0), SignalId(1)};
      root.localparams.emplace_back("W", Logic4::FromU64(32u, w, true));
      d.scopes.push_back(std::move(root));
      d.signals.push_back(make_sig(SignalId(0), ScopeId(0), "a", "tile.a", w, 0u, true, true));
      d.signals.push_back(make_sig(SignalId(1), ScopeId(0), "y", "tile.y", w, 0u, true, false));
      auto rhs = std::make_unique<svpp::ir::IrExpr>();
      rhs->cached_width = w;
      rhs->node = svpp::ir::BinaryIrExpr{.op = svpp::ir::IrBinaryOp::kAdd,
                                         .lhs = make_sig_rd(SignalId(0), w),
                                         .rhs = make_const(w, add_k)};
      svpp::ir::SimProcess pr;
      pr.id = ProcessId(0);
      pr.scope = ScopeId(0);
      pr.kind = svpp::ir::SimProcessKind::kContinuousAssign;
      pr.sensitivity = {{.signal = SignalId(0), .edge = svpp::ir::IrEdge::kLevel}};
      pr.body = make_assign(SignalId(1), w, std::move(rhs));
      pr.read_signals = {SignalId(0)};
      pr.write_signals = {SignalId(1)};
      d.processes.push_back(std::move(pr));
      d.RebuildPathIndices();
      return d;
    };

    const svpp::ir::SimDesign tile_w8 = make_tile_part(8u, 3u);
    const svpp::ir::SimDesign tile_w16 = make_tile_part(16u, 0x100u);

    auto build_host = [&]() {
      svpp::ir::SimDesign host;
      host.timescale = {.unit_exp = -9, .precision_exp = -12};
      svpp::ir::SimScope sc_tb{
          .id = ScopeId(0), .name = "tb", .full_path = "tb", .module_name = "tb"};
      sc_tb.children = {ScopeId(1), ScopeId(2), ScopeId(3)};
      svpp::ir::SimScope sc_u0{.id = ScopeId(1),
                               .parent = ScopeId(0),
                               .name = "u0",
                               .full_path = "tb.u0",
                               .module_name = "tile"};
      sc_u0.signals = {SignalId(0), SignalId(1)};
      sc_u0.localparams.emplace_back("W", Logic4::FromU64(32u, 8u, true));
      svpp::ir::SimScope sc_u1{.id = ScopeId(2),
                               .parent = ScopeId(0),
                               .name = "u1",
                               .full_path = "tb.u1",
                               .module_name = "tile"};
      sc_u1.signals = {SignalId(2), SignalId(3)};
      sc_u1.localparams.emplace_back("W", Logic4::FromU64(32u, 16u, true));
      svpp::ir::SimScope sc_u2{.id = ScopeId(3),
                               .parent = ScopeId(0),
                               .name = "u2",
                               .full_path = "tb.u2",
                               .module_name = "tile"};
      sc_u2.signals = {SignalId(4), SignalId(5)};
      sc_u2.localparams.emplace_back("W", Logic4::FromU64(32u, 8u, true));
      host.scopes.push_back(std::move(sc_tb));
      host.scopes.push_back(std::move(sc_u0));
      host.scopes.push_back(std::move(sc_u1));
      host.scopes.push_back(std::move(sc_u2));

      host.signals.push_back(make_sig(SignalId(0), ScopeId(1), "a", "tb.u0.a", 8u, 0u, true, true));
      host.signals.push_back(
          make_sig(SignalId(1), ScopeId(1), "y", "tb.u0.y", 8u, 0u, true, false));
      host.signals.push_back(
          make_sig(SignalId(2), ScopeId(2), "a", "tb.u1.a", 16u, 0u, true, true));
      host.signals.push_back(
          make_sig(SignalId(3), ScopeId(2), "y", "tb.u1.y", 16u, 0u, true, false));
      host.signals.push_back(make_sig(SignalId(4), ScopeId(3), "a", "tb.u2.a", 8u, 0u, true, true));
      host.signals.push_back(
          make_sig(SignalId(5), ScopeId(3), "y", "tb.u2.y", 8u, 0u, true, false));

      svpp::ir::BlockIrStmt blk;
      blk.stmts.push_back(make_assign(SignalId(0), 8u, make_const(8u, 0x10u)));
      blk.stmts.push_back(make_assign(SignalId(2), 16u, make_const(16u, 0x0234u)));
      blk.stmts.push_back(make_assign(SignalId(4), 8u, make_const(8u, 0x20u)));
      blk.stmts.push_back(make_delay(10u));
      std::vector<svpp::ir::IrExprPtr> dargs;
      dargs.push_back(make_sig_rd(SignalId(1), 8u));
      dargs.push_back(make_sig_rd(SignalId(3), 16u));
      dargs.push_back(make_sig_rd(SignalId(5), 8u));
      blk.stmts.push_back(make_display("TILE=%02x,%04x,%02x", std::move(dargs)));
      blk.stmts.push_back(make_finish());
      svpp::ir::SimProcess tb_p;
      tb_p.id = ProcessId(0);
      tb_p.scope = ScopeId(0);
      tb_p.kind = svpp::ir::SimProcessKind::kInitial;
      tb_p.body = std::make_unique<svpp::ir::IrStmt>(svpp::ir::IrStmt{.node = std::move(blk)});
      tb_p.write_signals = {SignalId(0), SignalId(2), SignalId(4)};
      tb_p.read_signals = {SignalId(1), SignalId(3), SignalId(5)};
      host.processes.push_back(std::move(tb_p));
      host.RebuildPathIndices();
      return host;
    };

    std::vector<svpp::ir::PartitionMountSpec> mounts;
    mounts.push_back(svpp::ir::PartitionMountSpec{
        .partition_design = &tile_w8,
        .module_name = "tile",
        .target_stub_full_paths = {"tb.u2", "tb.u0"},  // Unsorted input checks canonical sorting.
        .expected_params = {{"W", "8"}},
    });
    mounts.push_back(svpp::ir::PartitionMountSpec{
        .partition_design = &tile_w16,
        .module_name = "tile",
        .target_stub_full_paths = {"tb.u1"},
        .expected_params = {{"W", "16"}},
    });

    auto linked = svpp::ir::LinkModulePartitions(build_host(), mounts, {.max_jobs = 4u});
    ASSERT_TRUE(linked.has_value()) << linked.error().Format();
    EXPECT_EQ(linked->mounted_partitions, 2u);
    EXPECT_EQ(linked->mounted_instances, 3u);
    EXPECT_EQ(RunDesign(linked->design).stdout_text, "TILE=13,0334,23\n");

    // Reject duplicate stub paths and missing stub paths with ErrorCode::kElaboration.
    auto dup_mounts = mounts;
    dup_mounts[1].target_stub_full_paths.push_back("tb.u0");
    auto dup_res = svpp::ir::LinkModulePartitions(build_host(), dup_mounts);
    ASSERT_FALSE(dup_res.has_value());
    EXPECT_EQ(dup_res.error().code, ErrorCode::kElaboration);

    auto miss_mounts = mounts;
    miss_mounts[0].target_stub_full_paths.push_back("tb.u_missing");
    auto miss_res = svpp::ir::LinkModulePartitions(build_host(), miss_mounts);
    ASSERT_FALSE(miss_res.has_value());
    EXPECT_EQ(miss_res.error().code, ErrorCode::kElaboration);
  }

  // --- Case 2: 16 repeated tile instances sharing 1 ProcessTemplate set + live Kernel execution +
  // Serial vs Parallel determinism ---
  {
    constexpr uint32_t kNumTiles = 16u;
    svpp::ir::SimDesign tile_tmpl;
    tile_tmpl.timescale = {.unit_exp = -9, .precision_exp = -9};
    svpp::ir::SimScope root{
        .id = ScopeId(0), .name = "tcell", .full_path = "tcell", .module_name = "tcell"};
    root.signals = {SignalId(0), SignalId(1)};
    root.template_sig_table = {SignalId(0), SignalId(1)};
    tile_tmpl.scopes.push_back(std::move(root));
    tile_tmpl.signals.push_back(
        make_sig(SignalId(0), ScopeId(0), "din", "tcell.din", 8u, 0u, true, true));
    tile_tmpl.signals.push_back(
        make_sig(SignalId(1), ScopeId(0), "dout", "tcell.dout", 8u, 0u, true, false));

    // Template body uses template-relative signal slots (slot 0 = din, slot 1 = dout): dout = din +
    // 8'd5.
    const SignalId slot_din = svpp::ir::MakeTemplateSignalSlot(0u);
    const SignalId slot_dout = svpp::ir::MakeTemplateSignalSlot(1u);
    auto trhs = std::make_unique<svpp::ir::IrExpr>();
    trhs->cached_width = 8u;
    trhs->node = svpp::ir::BinaryIrExpr{.op = svpp::ir::IrBinaryOp::kAdd,
                                        .lhs = make_sig_rd(slot_din, 8u),
                                        .rhs = make_const(8u, 5u)};
    svpp::ir::ProcessTemplate tmpl;
    tmpl.id = svpp::ir::TemplateId(0);
    tmpl.kind = svpp::ir::SimProcessKind::kContinuousAssign;
    tmpl.body = make_assign(slot_dout, 8u, std::move(trhs));
    tmpl.sig_slots = {
        svpp::ir::TemplateSigSlotMeta{
            .slot = 0u, .width = 8u, .is_signed = false, .four_state = true},
        svpp::ir::TemplateSigSlotMeta{
            .slot = 1u, .width = 8u, .is_signed = false, .four_state = true},
    };
    tmpl.read_sig_slots = {0u};
    tmpl.write_sig_slots = {1u};
    tile_tmpl.process_templates.push_back(std::move(tmpl));

    svpp::ir::SimProcess pr;
    pr.id = ProcessId(0);
    pr.scope = ScopeId(0);
    pr.kind = svpp::ir::SimProcessKind::kContinuousAssign;
    pr.template_id = svpp::ir::TemplateId(0);
    pr.sensitivity = {{.signal = SignalId(0), .edge = svpp::ir::IrEdge::kLevel}};
    pr.read_signals = {SignalId(0)};
    pr.write_signals = {SignalId(1)};
    tile_tmpl.processes.push_back(std::move(pr));
    tile_tmpl.RebuildPathIndices();

    auto tile_name = [](uint32_t i) {
      return std::string("u") + (i < 10u ? "0" : "") + std::to_string(i);
    };

    auto build_grid_host = [&]() {
      svpp::ir::SimDesign host;
      host.timescale = {.unit_exp = -9, .precision_exp = -9};
      svpp::ir::SimScope sc_tb{
          .id = ScopeId(0), .name = "tb", .full_path = "tb", .module_name = "tb"};
      for (uint32_t i = 0; i < kNumTiles; ++i) {
        sc_tb.children.push_back(ScopeId(1u + i));
      }
      host.scopes.push_back(std::move(sc_tb));
      for (uint32_t i = 0; i < kNumTiles; ++i) {
        const std::string uname = tile_name(i);
        const std::string upath = "tb." + uname;
        const SignalId s_in(i * 2u);
        const SignalId s_out(i * 2u + 1u);
        svpp::ir::SimScope sc{.id = ScopeId(1u + i),
                              .parent = ScopeId(0),
                              .name = uname,
                              .full_path = upath,
                              .module_name = "tcell"};
        sc.signals = {s_in, s_out};
        host.scopes.push_back(std::move(sc));
        host.signals.push_back(
            make_sig(s_in, ScopeId(1u + i), "din", upath + ".din", 8u, 0u, true, true));
        host.signals.push_back(
            make_sig(s_out, ScopeId(1u + i), "dout", upath + ".dout", 8u, 0u, true, false));
      }
      svpp::ir::BlockIrStmt blk;
      svpp::ir::SimProcess tb_p;
      tb_p.id = ProcessId(0);
      tb_p.scope = ScopeId(0);
      tb_p.kind = svpp::ir::SimProcessKind::kInitial;
      for (uint32_t i = 0; i < kNumTiles; ++i) {
        blk.stmts.push_back(make_assign(SignalId(i * 2u), 8u, make_const(8u, 10u + i)));
        tb_p.write_signals.push_back(SignalId(i * 2u));
      }
      blk.stmts.push_back(make_delay(1u));
      // Sum all 16 tile outputs into display check: u00.dout, u07.dout, u15.dout.
      std::vector<svpp::ir::IrExprPtr> dargs;
      dargs.push_back(make_sig_rd(SignalId(1u), 8u));
      dargs.push_back(make_sig_rd(SignalId(15u), 8u));
      dargs.push_back(make_sig_rd(SignalId(31u), 8u));
      tb_p.read_signals = {SignalId(1u), SignalId(15u), SignalId(31u)};
      blk.stmts.push_back(make_display("TMPL16=%0d,%0d,%0d", std::move(dargs)));
      blk.stmts.push_back(make_finish());
      tb_p.body = std::make_unique<svpp::ir::IrStmt>(svpp::ir::IrStmt{.node = std::move(blk)});
      host.processes.push_back(std::move(tb_p));
      host.RebuildPathIndices();
      return host;
    };

    std::vector<std::string> paths;
    paths.reserve(kNumTiles);
    for (uint32_t i = 0; i < kNumTiles; ++i) {
      // Deliberately reverse order to exercise canonical sorting.
      paths.push_back("tb." + tile_name(kNumTiles - 1u - i));
    }
    svpp::ir::PartitionMountSpec spec{
        .partition_design = &tile_tmpl,
        .module_name = "tcell",
        .target_stub_full_paths = paths,
    };

    auto linked_serial =
        svpp::ir::LinkModulePartitions(build_grid_host(), std::span(&spec, 1u), {.max_jobs = 1u});
    ASSERT_TRUE(linked_serial.has_value()) << linked_serial.error().Format();
    auto linked_par =
        svpp::ir::LinkModulePartitions(build_grid_host(), std::span(&spec, 1u), {.max_jobs = 4u});
    ASSERT_TRUE(linked_par.has_value()) << linked_par.error().Format();

    EXPECT_EQ(linked_serial->mounted_instances, kNumTiles);
    EXPECT_EQ(linked_par->mounted_instances, kNumTiles);
    // All 16 mounted tiles must share ONE ProcessTemplate entry.
    EXPECT_EQ(linked_serial->design.process_templates.size(), 1u);
    EXPECT_EQ(linked_par->design.process_templates.size(), 1u);

    // Serial vs parallel outputs must be bit-for-bit identical via
    // svpp::ir::SerializeSimDesignToBuffer.
    auto bytes_serial = svpp::ir::SerializeSimDesignToBuffer(linked_serial->design);
    auto bytes_par = svpp::ir::SerializeSimDesignToBuffer(linked_par->design);
    ASSERT_TRUE(bytes_serial.has_value()) << bytes_serial.error().Format();
    ASSERT_TRUE(bytes_par.has_value()) << bytes_par.error().Format();
    EXPECT_EQ(*bytes_serial, *bytes_par);

    // Live Kernel execution verifies each tile runs with its own template_sig_table binding.
    EXPECT_EQ(RunDesign(linked_par->design).stdout_text, "TMPL16=15,22,30\n");
  }

  // --- Case 3: Two distinct cached partitions driving the SAME shared parent `inout` `wor` bus ---
  {
    auto make_wor_drv_part = [&](std::string mod_name, Logic4 drv_val) {
      svpp::ir::SimDesign d;
      d.timescale = {.unit_exp = -9, .precision_exp = -9};
      svpp::ir::SimScope root{
          .id = ScopeId(0), .name = mod_name, .full_path = mod_name, .module_name = mod_name};
      root.signals = {SignalId(0)};
      d.scopes.push_back(std::move(root));
      auto io =
          make_sig(SignalId(0), ScopeId(0), "bus", mod_name + ".bus", 8u, 0u, true, false, true);
      io.net_kind = NetKind::kWor;
      io.backing_net = NetId(0);
      d.signals.push_back(std::move(io));
      svpp::ir::SimNet net;
      net.id = NetId(0);
      net.signal = SignalId(0);
      net.kind = NetKind::kWor;
      net.width = 8u;
      net.drivers.push_back(svpp::ir::NetDriverSlot{.id = DriverId(0), .bit_lsb = 0u, .width = 8u});
      d.nets.push_back(std::move(net));
      auto rhs = std::make_unique<svpp::ir::IrExpr>();
      rhs->cached_width = 8u;
      rhs->node = svpp::ir::ConstExpr{.value = drv_val};
      svpp::ir::SimProcess pr;
      pr.id = ProcessId(0);
      pr.scope = ScopeId(0);
      pr.kind = svpp::ir::SimProcessKind::kContinuousAssign;
      pr.cont_net_target =
          svpp::ir::NetDriverTarget{.net = NetId(0), .driver = DriverId(0), .width = 8u};
      pr.cont_rhs = std::move(rhs);
      pr.write_signals = {SignalId(0)};
      d.processes.push_back(std::move(pr));
      d.RebuildPathIndices();
      return d;
    };

    // Part A drives 8'b1010_000z (0xA0 with bit 0 = Z); Part B drives 8'b0000_0101 (0x05).
    // Under IEEE 1800 4-state `wor`, bit 0 resolves (Z wor 1) -> 1, yielding 8'hA5.
    const Logic4 val_a = Logic4::FromPlanes(8u, false, {0xA1u}, {0x01u});  // bit0: val=1,xz=1 => Z
    const Logic4 val_b = Logic4::FromU64(8u, 0x05u, false);
    const svpp::ir::SimDesign part_a = make_wor_drv_part("drv_a", val_a);
    const svpp::ir::SimDesign part_b = make_wor_drv_part("drv_b", val_b);

    svpp::ir::SimDesign host;
    host.timescale = {.unit_exp = -9, .precision_exp = -9};
    svpp::ir::SimScope sc_tb{
        .id = ScopeId(0), .name = "tb", .full_path = "tb", .module_name = "tb"};
    sc_tb.children = {ScopeId(1), ScopeId(2)};
    sc_tb.signals = {SignalId(0)};
    svpp::ir::SimScope sc_ua{.id = ScopeId(1),
                             .parent = ScopeId(0),
                             .name = "u_a",
                             .full_path = "tb.u_a",
                             .module_name = "drv_a"};
    sc_ua.signal_aliases = {0u};
    svpp::ir::SimScope sc_ub{.id = ScopeId(2),
                             .parent = ScopeId(0),
                             .name = "u_b",
                             .full_path = "tb.u_b",
                             .module_name = "drv_b"};
    sc_ub.signal_aliases = {1u};
    host.scopes.push_back(std::move(sc_tb));
    host.scopes.push_back(std::move(sc_ua));
    host.scopes.push_back(std::move(sc_ub));

    auto bus_sig = make_sig(SignalId(0), ScopeId(0), "bus", "tb.bus", 8u, 0u);
    bus_sig.net_kind = NetKind::kWor;
    bus_sig.backing_net = NetId(0);
    host.signals.push_back(std::move(bus_sig));
    host.signal_aliases.push_back(svpp::ir::SimSignalAlias{.scope = ScopeId(1),
                                                           .name = "bus",
                                                           .full_path = "tb.u_a.bus",
                                                           .target = SignalId(0),
                                                           .net_kind = NetKind::kWor,
                                                           .is_port = true,
                                                           .is_inout = true});
    host.signal_aliases.push_back(svpp::ir::SimSignalAlias{.scope = ScopeId(2),
                                                           .name = "bus",
                                                           .full_path = "tb.u_b.bus",
                                                           .target = SignalId(0),
                                                           .net_kind = NetKind::kWor,
                                                           .is_port = true,
                                                           .is_inout = true});

    svpp::ir::SimNet bus_net;
    bus_net.id = NetId(0);
    bus_net.signal = SignalId(0);
    bus_net.kind = NetKind::kWor;
    bus_net.width = 8u;
    host.nets.push_back(std::move(bus_net));

    svpp::ir::BlockIrStmt blk;
    blk.stmts.push_back(make_delay(1u));
    std::vector<svpp::ir::IrExprPtr> dargs;
    dargs.push_back(make_sig_rd(SignalId(0), 8u));
    blk.stmts.push_back(make_display("WOR=%02x", std::move(dargs)));
    blk.stmts.push_back(make_finish());
    svpp::ir::SimProcess tb_p;
    tb_p.id = ProcessId(0);
    tb_p.scope = ScopeId(0);
    tb_p.kind = svpp::ir::SimProcessKind::kInitial;
    tb_p.body = std::make_unique<svpp::ir::IrStmt>(svpp::ir::IrStmt{.node = std::move(blk)});
    tb_p.read_signals = {SignalId(0)};
    host.processes.push_back(std::move(tb_p));
    host.RebuildPathIndices();

    std::vector<svpp::ir::PartitionMountSpec> mounts = {
        {.partition_design = &part_a, .module_name = "drv_a", .target_stub_full_paths = {"tb.u_a"}},
        {.partition_design = &part_b, .module_name = "drv_b", .target_stub_full_paths = {"tb.u_b"}},
    };
    auto linked = svpp::ir::LinkModulePartitions(std::move(host), mounts, {.max_jobs = 4u});
    ASSERT_TRUE(linked.has_value()) << linked.error().Format();
    EXPECT_EQ(linked->merged_inout_nets, 2u);
    ASSERT_EQ(linked->design.nets.size(), 1u);
    ASSERT_EQ(linked->design.nets[0].drivers.size(), 2u);
    EXPECT_NE(linked->design.nets[0].drivers[0].id, linked->design.nets[0].drivers[1].id);
    EXPECT_EQ(RunDesign(linked->design).stdout_text, "WOR=a5\n");
  }

  // --- Case 4: Host-wins `pkg::*` subprogram override + distinct `$unit_p0::` vs `$unit_p1::`
  // isolation ---
  {
    auto make_pkg_sub = [&](uint32_t id, uint64_t add_val) {
      svpp::ir::SimSubprogram sub;
      sub.id = id;
      sub.full_path = "shared_pkg::calc";
      sub.is_task = false;
      sub.returns_void = false;
      sub.return_slot = 0u;
      sub.return_width = 8u;
      sub.args.push_back(svpp::ir::SubprogramArgMeta{
          .name = "x", .dir = svpp::ir::ArgDir::kInput, .local_slot = 1u, .width = 8u});
      svpp::ir::LocalSlotMeta m_ret{.name = "calc", .width = 8u};
      svpp::ir::LocalSlotMeta m_arg{.name = "x", .width = 8u};
      sub.locals = {m_ret, m_arg};
      auto arg_rd = std::make_unique<svpp::ir::IrExpr>();
      arg_rd->cached_width = 8u;
      arg_rd->node = svpp::ir::LocalReadExpr{.slot = 1u};
      auto sum = std::make_unique<svpp::ir::IrExpr>();
      sum->cached_width = 8u;
      sum->node = svpp::ir::BinaryIrExpr{.op = svpp::ir::IrBinaryOp::kAdd,
                                         .lhs = std::move(arg_rd),
                                         .rhs = make_const(8u, add_val)};
      auto ret = std::make_unique<svpp::ir::IrStmt>();
      ret->node = svpp::ir::ReturnIrStmt{.value = std::move(sum)};
      sub.body.push_back(std::move(ret));
      return sub;
    };

    auto make_part_with_pkg_and_unit = [&](std::string mod_name, uint64_t stale_pkg_add,
                                           uint64_t unit_init) {
      svpp::ir::SimDesign d;
      d.timescale = {.unit_exp = -9, .precision_exp = -9};
      svpp::ir::SimScope sc_root{
          .id = ScopeId(0), .name = mod_name, .full_path = mod_name, .module_name = mod_name};
      sc_root.signals = {SignalId(0)};
      svpp::ir::SimScope sc_unit{
          .id = ScopeId(1), .name = "$unit", .full_path = "$unit", .module_name = "$unit"};
      sc_unit.signals = {SignalId(1)};
      d.scopes.push_back(std::move(sc_root));
      d.scopes.push_back(std::move(sc_unit));
      d.signals.push_back(
          make_sig(SignalId(0), ScopeId(0), "y", mod_name + ".y", 8u, 0u, true, false));
      d.signals.push_back(make_sig(SignalId(1), ScopeId(1), "uval", "$unit::uval", 8u, unit_init));
      d.subprograms.push_back(make_pkg_sub(0u, stale_pkg_add));
      d.classes.push_back(svpp::ir::SimClassDef{.id = sv::ClassId(0), .name = "$unit::u_cls"});
      d.class_by_name["$unit::u_cls"] = sv::ClassId(0);
      svpp::ir::SimCovergroup cg;
      cg.id = 0u;
      cg.name = "$unit::u_cg";
      cg.spec.name = "$unit::u_cg";
      cg.owner_scope = ScopeId(1);
      d.covergroups.push_back(std::move(cg));
      d.covergroup_by_name["$unit::u_cg"] = 0u;

      // Initial process: y = shared_pkg::calc($unit::uval)
      auto call_e = std::make_unique<svpp::ir::IrExpr>();
      call_e->cached_width = 8u;
      svpp::ir::FuncCallIrExpr call_node;
      call_node.subprogram_id = 0u;
      call_node.args.push_back(make_sig_rd(SignalId(1), 8u));
      call_e->node = std::move(call_node);
      svpp::ir::SimProcess pr;
      pr.id = ProcessId(0);
      pr.scope = ScopeId(0);
      pr.kind = svpp::ir::SimProcessKind::kInitial;
      pr.body = make_assign(SignalId(0), 8u, std::move(call_e));
      pr.read_signals = {SignalId(1)};
      pr.write_signals = {SignalId(0)};
      d.processes.push_back(std::move(pr));
      d.RebuildPathIndices();
      return d;
    };

    // Cached partitions both contain stale `shared_pkg::calc(x) = x + 1`, with distinct
    // `$unit::uval` (5 and 20).
    const svpp::ir::SimDesign p0 = make_part_with_pkg_and_unit("m_a", 1u, 5u);
    const svpp::ir::SimDesign p1 = make_part_with_pkg_and_unit("m_b", 1u, 20u);

    // Host has freshly lowered `shared_pkg::calc(x) = x + 10` (host must win!).
    svpp::ir::SimDesign host;
    host.timescale = {.unit_exp = -9, .precision_exp = -9};
    svpp::ir::SimScope sc_tb{
        .id = ScopeId(0), .name = "tb", .full_path = "tb", .module_name = "tb"};
    sc_tb.children = {ScopeId(1), ScopeId(2)};
    svpp::ir::SimScope sc_a{.id = ScopeId(1),
                            .parent = ScopeId(0),
                            .name = "ua",
                            .full_path = "tb.ua",
                            .module_name = "m_a"};
    sc_a.signals = {SignalId(0)};
    svpp::ir::SimScope sc_b{.id = ScopeId(2),
                            .parent = ScopeId(0),
                            .name = "ub",
                            .full_path = "tb.ub",
                            .module_name = "m_b"};
    sc_b.signals = {SignalId(1)};
    host.scopes.push_back(std::move(sc_tb));
    host.scopes.push_back(std::move(sc_a));
    host.scopes.push_back(std::move(sc_b));
    host.signals.push_back(make_sig(SignalId(0), ScopeId(1), "y", "tb.ua.y", 8u, 0u, true, false));
    host.signals.push_back(make_sig(SignalId(1), ScopeId(2), "y", "tb.ub.y", 8u, 0u, true, false));
    host.subprograms.push_back(make_pkg_sub(0u, 10u));

    svpp::ir::BlockIrStmt blk;
    blk.stmts.push_back(make_delay(1u));
    std::vector<svpp::ir::IrExprPtr> dargs;
    dargs.push_back(make_sig_rd(SignalId(0), 8u));
    dargs.push_back(make_sig_rd(SignalId(1), 8u));
    blk.stmts.push_back(make_display("PKG_UNIT=%0d,%0d", std::move(dargs)));
    blk.stmts.push_back(make_finish());
    svpp::ir::SimProcess tb_p;
    tb_p.id = ProcessId(0);
    tb_p.scope = ScopeId(0);
    tb_p.kind = svpp::ir::SimProcessKind::kInitial;
    tb_p.body = std::make_unique<svpp::ir::IrStmt>(svpp::ir::IrStmt{.node = std::move(blk)});
    tb_p.read_signals = {SignalId(0), SignalId(1)};
    host.processes.push_back(std::move(tb_p));
    host.RebuildPathIndices();

    std::vector<svpp::ir::PartitionMountSpec> mounts = {
        {.partition_design = &p0, .module_name = "m_a", .target_stub_full_paths = {"tb.ua"}},
        {.partition_design = &p1, .module_name = "m_b", .target_stub_full_paths = {"tb.ub"}},
    };
    auto linked = svpp::ir::LinkModulePartitions(std::move(host), mounts, {.max_jobs = 4u});
    ASSERT_TRUE(linked.has_value()) << linked.error().Format();

    // Host `shared_pkg::calc` won for BOTH partitions (deduped twice, only 1 subprogram in design).
    EXPECT_EQ(linked->design.subprograms.size(), 1u);
    EXPECT_GE(linked->deduped_pkg_syms, 2u);

    // Distinct `$unit_p0::` and `$unit_p1::` isolation for scopes, signals, classes, covergroups.
    EXPECT_TRUE(linked->design.FindScope("$unit_p0").has_value());
    EXPECT_TRUE(linked->design.FindScope("$unit_p1").has_value());
    EXPECT_TRUE(linked->design.FindSignal("$unit_p0::uval").has_value());
    EXPECT_TRUE(linked->design.FindSignal("$unit_p1::uval").has_value());
    EXPECT_TRUE(linked->design.class_by_name.contains("$unit_p0::u_cls"));
    EXPECT_TRUE(linked->design.class_by_name.contains("$unit_p1::u_cls"));
    ASSERT_TRUE(linked->design.covergroup_by_name.contains("$unit_p0::u_cg"));
    ASSERT_TRUE(linked->design.covergroup_by_name.contains("$unit_p1::u_cg"));
    const uint32_t cg0 = linked->design.covergroup_by_name.at("$unit_p0::u_cg");
    const uint32_t cg1 = linked->design.covergroup_by_name.at("$unit_p1::u_cg");
    EXPECT_EQ(linked->design.covergroups[cg0].spec.name, "$unit_p0::u_cg");
    EXPECT_EQ(linked->design.covergroups[cg1].spec.name, "$unit_p1::u_cg");

    // Host `calc(x) = x + 10` executed on distinct `$unit_p0::uval` (5) and `$unit_p1::uval` (20):
    // 5 + 10 = 15, 20 + 10 = 30.
    EXPECT_EQ(RunDesign(linked->design).stdout_text, "PKG_UNIT=15,30\n");
  }

  // Sub-test 5: Linker fails closed on mismatched top-level port widths (both direct stub signal
  // and collapsed host alias target).
  {
    auto make_sig_w = [](SignalId id, ScopeId sc, std::string name, std::string full, uint32_t w,
                         bool is_port) {
      svpp::ir::SimSignal s;
      s.id = id;
      s.scope = sc;
      s.name = std::move(name);
      s.full_path = std::move(full);
      s.width = w;
      s.msb = static_cast<int32_t>(w) - 1;
      s.lsb = 0;
      s.is_port = is_port;
      s.init_val = Logic4::Zero(w, false);
      return s;
    };

    svpp::ir::SimDesign part;
    part.timescale = {.unit_exp = -9, .precision_exp = -9};
    svpp::ir::SimScope psc{
        .id = ScopeId(0), .name = "dut", .full_path = "dut", .module_name = "dut"};
    psc.signals = {SignalId(0)};
    part.scopes.push_back(std::move(psc));
    part.signals.push_back(make_sig_w(SignalId(0), ScopeId(0), "y", "dut.y", 8u, true));
    part.RebuildPathIndices();

    // Case A: Stub signal port has width 1 while partition port has width 8.
    svpp::ir::SimDesign host_stub;
    host_stub.timescale = {.unit_exp = -9, .precision_exp = -9};
    svpp::ir::SimScope htop{.id = ScopeId(0), .name = "tb", .full_path = "tb", .module_name = "tb"};
    htop.children = {ScopeId(1)};
    svpp::ir::SimScope hsub{.id = ScopeId(1),
                            .parent = ScopeId(0),
                            .name = "u0",
                            .full_path = "tb.u0",
                            .module_name = "dut"};
    hsub.signals = {SignalId(0)};
    host_stub.scopes.push_back(std::move(htop));
    host_stub.scopes.push_back(std::move(hsub));
    host_stub.signals.push_back(make_sig_w(SignalId(0), ScopeId(1), "y", "tb.u0.y", 1u, true));
    host_stub.RebuildPathIndices();

    svpp::ir::PartitionMountSpec spec_a{
        .partition_design = &part, .module_name = "dut", .target_stub_full_paths = {"tb.u0"}};
    auto res_a = svpp::ir::LinkModulePartitions(std::move(host_stub), std::span(&spec_a, 1u));
    ASSERT_FALSE(res_a.has_value());
    EXPECT_EQ(res_a.error().code, ErrorCode::kElaboration);

    // Case B: Collapsed host alias target has width 4 while partition port has width 8.
    svpp::ir::SimDesign host_alias;
    host_alias.timescale = {.unit_exp = -9, .precision_exp = -9};
    svpp::ir::SimScope atop{.id = ScopeId(0), .name = "tb", .full_path = "tb", .module_name = "tb"};
    atop.children = {ScopeId(1)};
    atop.signals = {SignalId(0)};
    svpp::ir::SimScope asub{.id = ScopeId(1),
                            .parent = ScopeId(0),
                            .name = "u0",
                            .full_path = "tb.u0",
                            .module_name = "dut"};
    asub.signal_aliases = {0u};
    host_alias.scopes.push_back(std::move(atop));
    host_alias.scopes.push_back(std::move(asub));
    host_alias.signals.push_back(make_sig_w(SignalId(0), ScopeId(0), "w", "tb.w", 4u, false));
    host_alias.signal_aliases.push_back(svpp::ir::SimSignalAlias{.scope = ScopeId(1),
                                                                 .name = "y",
                                                                 .full_path = "tb.u0.y",
                                                                 .target = SignalId(0),
                                                                 .is_port = true});
    host_alias.RebuildPathIndices();

    auto res_b = svpp::ir::LinkModulePartitions(std::move(host_alias), std::span(&spec_a, 1u));
    ASSERT_FALSE(res_b.has_value());
    EXPECT_EQ(res_b.error().code, ErrorCode::kElaboration);
  }
}

}  // namespace
