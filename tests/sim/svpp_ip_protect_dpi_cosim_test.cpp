/// @file svpp_ip_protect_dpi_cosim_test.cpp
/// @brief Verification suite for IEEE 1735-2014 IP Protection, IEEE 1800-2023 §35 DPI-C
///        Re-Entrancy & Open Arrays, and Mixed-Language Multi-Domain Co-Simulation
///        (5 subsystems x 4 regimes = 20 corners).

#include <gtest/gtest.h>

#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <limits>
#include <sstream>
#include <string>
#include <unordered_map>
#include <vector>

#include "svpp/dpi/dpi.hpp"
#include "svpp/dpi/svdpi.h"
#include "svpp/frontend/ip_protect.hpp"
#include "svpp/frontend/lower.hpp"
#include "svpp/sc/cosim.hpp"
#include "svpp/sim/kernel.hpp"
#include "svpp/vpi/vpi.hpp"
#include "svpp/wavedb/fst.hpp"
#include "svpp/wavedb/wavedb.hpp"

namespace {

using namespace svpp;

std::string ReadWholeFile(const std::filesystem::path& p) {
  std::ifstream ifs(p, std::ios::binary);
  std::ostringstream ss;
  ss << ifs.rdbuf();
  return ss.str();
}

std::filesystem::path MakeTempDir(std::string_view tag) {
  auto dir = std::filesystem::temp_directory_path() / ("svpp_" + std::string(tag));
  std::filesystem::create_directories(dir);
  return dir;
}

class SimpleScAdapter final : public sc::ScModelAdapter {
 public:
  std::unordered_map<std::string, Logic4> in_ports;
  std::unordered_map<std::string, Logic4> out_ports;
  std::unordered_map<std::string, double> in_reals;
  std::unordered_map<std::string, double> out_reals;
  std::function<void(uint64_t, SimpleScAdapter&)> on_settle;
  std::function<std::optional<uint64_t>(uint64_t)> on_next_event;
  uint64_t last_time = 0;

  void WritePort(std::string_view sc_port, const Logic4& value) override {
    in_ports[std::string(sc_port)] = value;
  }
  void WriteRealPort(std::string_view sc_port, double value) override {
    in_reals[std::string(sc_port)] = value;
  }
  void AdvanceTo(uint64_t target_time) override { last_time = target_time; }
  void SettleDeltas(uint64_t target_time) override {
    last_time = target_time;
    if (on_settle) {
      on_settle(target_time, *this);
    }
  }
  std::optional<Logic4> ReadPort(std::string_view sc_port) const override {
    auto it = out_ports.find(std::string(sc_port));
    return (it != out_ports.end()) ? std::optional<Logic4>(it->second) : std::nullopt;
  }
  std::optional<double> ReadRealPort(std::string_view sc_port) const override {
    auto it = out_reals.find(std::string(sc_port));
    return (it != out_reals.end()) ? std::optional<double>(it->second) : std::nullopt;
  }
  std::optional<uint64_t> NextEventTime(uint64_t current_time) const override {
    return on_next_event ? on_next_event(current_time) : std::nullopt;
  }
};

// =============================================================================
// Subsystem 1: ieee1735_decrypt_rights (4 regimes)
// =============================================================================

TEST(SvppIpProtectDpiCosimTest, IpProtectDecryptRights_FunctionalBaseline) {
  constexpr std::string_view kSecretIp = R"sv(
module secret_mixer(input logic [7:0] din, output logic [7:0] out_val);
  logic [7:0] vault_secret_key = 8'h5A;
  logic [7:0] hidden_stage_reg;
  always_comb begin
    hidden_stage_reg = din ^ vault_secret_key;
    out_val = hidden_stage_reg + 8'h03;
  end
endmodule
)sv";

  frontend::IpEncryptOptions enc;
  enc.key_owner = "acme_silicon";
  enc.key_name = "mixer_k1";
  enc.data_method = "aes128-cbc";
  enc.key_bytes = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};
  enc.rights.allow_waveform = false;
  enc.rights.allow_vpi = false;
  enc.rights.allow_debug = false;
  enc.rights.error_handling = ir::IpErrorHandling::kRedact;
  enc.rights.viewport_signals = {"out_val"};

  auto env = frontend::EncryptEnvelope1735(kSecretIp, enc);
  ASSERT_TRUE(env.has_value()) << env.error().Format();
  EXPECT_EQ(env->find("vault_secret_key"), std::string::npos);

  const std::string full_sv = *env + R"sv(
module top;
  logic [7:0] x = 8'h10;
  wire [7:0] y;
  secret_mixer u_ip(.din(x), .out_val(y));
  initial begin
    #1;
    $display("OUT=%02h", y);
    x = 8'hA5;
    #1;
    $display("OUT2=%02h", y);
    $finish;
  end
endmodule
)sv";

  frontend::IpKeyStore ks;
  ks.AddKey("acme_silicon", "mixer_k1", enc.key_bytes);
  frontend::CompileOptions copts;
  copts.ip_key_resolver = ks.AsResolver();

  auto cres = frontend::CompileStringWithDiagnostics("protected_ip.sv", full_sv, copts);
  ASSERT_TRUE(cres.Ok()) << cres.diagnostics.FirstError().Format();
  // Zero plaintext leakage in retained SourceManager!
  for (const auto& f : cres.sources->Files()) {
    EXPECT_EQ(f.content.find("vault_secret_key"), std::string::npos);
    EXPECT_EQ(f.content.find("hidden_stage_reg"), std::string::npos);
  }
  sim::Kernel kernel(*cres.design);
  auto r = kernel.Run();
  ASSERT_TRUE(r.has_value()) << r.error().Format();
  // (0x10 ^ 0x5A) + 3 = 0x4A + 3 = 0x4D; (0xA5 ^ 0x5A) + 3 = 0xFF + 3 = 0x02
  EXPECT_NE(r->stdout_text.find("OUT=4d"), std::string::npos) << r->stdout_text;
  EXPECT_NE(r->stdout_text.find("OUT2=02"), std::string::npos) << r->stdout_text;
}

TEST(SvppIpProtectDpiCosimTest, IpProtectDecryptRights_HighFanoutScale) {
  constexpr std::string_view kIpA = R"sv(
module ip_lane_a(input logic [7:0] a, output logic [7:0] y);
  logic [7:0] private_salt_a = 8'h11;
  assign y = a + private_salt_a;
endmodule
)sv";
  constexpr std::string_view kIpB = R"sv(
module ip_lane_b(input logic [7:0] a, output logic [7:0] y);
  logic [7:0] private_salt_b = 8'h22;
  assign y = a ^ private_salt_b;
endmodule
)sv";

  frontend::IpEncryptOptions ea;
  ea.key_owner = "vendor_a";
  ea.key_name = "k_aes";
  ea.data_method = "aes128-cbc";
  ea.key_bytes = {'a', 'e', 's', 'k', 'e', 'y', '0', '1', '2', '3', '4', '5', '6', '7', '8', '9'};
  ea.rights.viewport_signals = {"y"};

  frontend::IpEncryptOptions eb;
  eb.key_owner = "vendor_b";
  eb.key_name = "k_xor";
  eb.data_method = "xor-stream";
  eb.key_bytes = {'x', 'o', 'r', 's', 'e', 'c', 'r', 'e', 't'};
  eb.rights.viewport_signals = {"y"};

  auto enc_a = frontend::EncryptEnvelope1735(kIpA, ea);
  auto enc_b = frontend::EncryptEnvelope1735(kIpB, eb);
  ASSERT_TRUE(enc_a.has_value() && enc_b.has_value());

  std::string sv = *enc_a + "\n" + *enc_b + "\nmodule top;\n";
  for (int i = 0; i < 8; ++i) {
    sv += "  logic [7:0] in_a_" + std::to_string(i) + " = 8'd" + std::to_string(i * 3) + ";\n";
    sv += "  wire [7:0] mid_" + std::to_string(i) + ", out_" + std::to_string(i) + ";\n";
    sv += "  ip_lane_a ua_" + std::to_string(i) + "(.a(in_a_" + std::to_string(i) + "), .y(mid_" +
          std::to_string(i) + "));\n";
    sv += "  ip_lane_b ub_" + std::to_string(i) + "(.a(mid_" + std::to_string(i) + "), .y(out_" +
          std::to_string(i) + "));\n";
  }
  sv += "  initial begin #1; $display(\"SUM=%0d\", out_0 + out_7); $finish; end\nendmodule\n";

  frontend::IpKeyStore ks;
  ks.AddKey("vendor_a", "k_aes", ea.key_bytes);
  ks.AddKey("vendor_b", "k_xor", eb.key_bytes);
  frontend::CompileOptions copts;
  copts.ip_key_resolver = ks.AsResolver();

  auto design = frontend::CompileString("multi_ip.sv", sv, copts);
  ASSERT_TRUE(design.has_value()) << design.error().Format();
  sim::Kernel kernel(*design);
  auto r = kernel.Run();
  ASSERT_TRUE(r.has_value()) << r.error().Format();
  const uint32_t expected = ((0u + 0x11u) ^ 0x22u) + ((21u + 0x11u) ^ 0x22u);
  EXPECT_NE(r->stdout_text.find("SUM=" + std::to_string(expected)), std::string::npos)
      << r->stdout_text;
}

TEST(SvppIpProtectDpiCosimTest, IpProtectDecryptRights_ErrorIsolationSecurity) {
  constexpr std::string_view kBrokenIp = R"sv(
module broken_secret_ip(input logic a, output logic y);
  logic super_secret_internal_wire;
  assign y = super_secret_internal_wire + nonexistent_secret_signal;
endmodule
)sv";

  frontend::IpEncryptOptions enc;
  enc.key_owner = "sec_vendor";
  enc.key_name = "sec_key";
  enc.key_bytes = {10, 20, 30, 40, 50, 60, 70, 80, 90, 100, 110, 120, 130, 140, 150, 160};
  enc.rights.error_handling = ir::IpErrorHandling::kRedact;
  auto env = frontend::EncryptEnvelope1735(kBrokenIp, enc);
  ASSERT_TRUE(env.has_value());

  // 1. Wrong key must fail cleanly.
  frontend::IpKeyStore bad_ks;
  bad_ks.AddKeyString("sec_vendor", "sec_key", "wrong_key_material_0000");
  frontend::CompileOptions bad_opts;
  bad_opts.ip_key_resolver = bad_ks.AsResolver();
  auto bad_res = frontend::CompileStringWithDiagnostics("bad_key.sv", *env, bad_opts);
  EXPECT_FALSE(bad_res.Ok());

  // 2. Valid key with error inside protected IP must redact diagnostics & source snippets.
  frontend::IpKeyStore good_ks;
  good_ks.AddKey("sec_vendor", "sec_key", enc.key_bytes);
  frontend::CompileOptions good_opts;
  good_opts.ip_key_resolver = good_ks.AsResolver();
  const std::string full = *env + "\nmodule top; logic a, y; broken_secret_ip u(a, y); endmodule\n";
  auto cres = frontend::CompileStringWithDiagnostics("err_ip.sv", full, good_opts);
  EXPECT_FALSE(cres.Ok());
  const std::string rendered =
      RenderHuman(cres.diagnostics, cres.sources->MakeSourceLookup(), false);
  const std::string json_diag =
      svpp::RenderJson(cres.diagnostics, cres.sources->MakeSourceLookup());
  EXPECT_EQ(rendered.find("super_secret_internal_wire"), std::string::npos) << rendered;
  EXPECT_EQ(rendered.find("nonexistent_secret_signal"), std::string::npos) << rendered;
  EXPECT_EQ(json_diag.find("super_secret_internal_wire"), std::string::npos) << json_diag;
}

TEST(SvppIpProtectDpiCosimTest, IpProtectDecryptRights_MultiDomainCosim) {
  constexpr std::string_view kIp = R"sv(
module enc_gain(input logic [7:0] x, output logic [7:0] y);
  logic [7:0] secret_bias = 8'd7;
  assign y = x + secret_bias;
endmodule
)sv";
  frontend::IpEncryptOptions enc;
  enc.key_bytes = {3, 1, 4, 1, 5, 9, 2, 6, 5, 3, 5, 8, 9, 7, 9, 3};
  enc.rights.viewport_signals = {"y"};
  auto env = frontend::EncryptEnvelope1735(kIp, enc);
  ASSERT_TRUE(env.has_value());

  const std::string sv = *env + R"sv(
module top;
  logic [7:0] x = 8'd0;
  wire [7:0] y;
  enc_gain u_ip(.x(x), .y(y));
  initial begin
    #5 x = 8'd10;
    #5 x = 8'd20;
    #5 $finish;
  end
endmodule
)sv";
  frontend::IpKeyStore ks;
  ks.AddKey(enc.key_owner, enc.key_name, enc.key_bytes);
  frontend::CompileOptions copts;
  copts.ip_key_resolver = ks.AsResolver();
  auto design = frontend::CompileString("ip_cosim.sv", sv, copts);
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  SimpleScAdapter ref;
  ref.on_settle = [](uint64_t, SimpleScAdapter& self) {
    const uint64_t xv = self.in_ports["x"].ToU64().value_or(0);
    self.out_ports["y"] = Logic4::FromU64(8, (xv + 7u) & 0xFFu);
  };
  sc::CosimCoordinator coord(
      *design, ref,
      {
          {.sv_path = "top.x", .sc_port = "x", .width = 8, .sv_to_sc = true},
          {.sv_path = "top.y", .sc_port = "y", .width = 8, .sv_to_sc = false},
      });
  auto rep = coord.Run();
  ASSERT_TRUE(rep.has_value()) << rep.error().Format();
  EXPECT_TRUE(rep->equivalent);
  // Internal secret_bias must be hidden from WaveDb inspection.
  const auto pkt = rep->sv_wavedb.InspectState(10, "*secret_bias*");
  EXPECT_EQ(pkt.total_matched, 0u);
}

// =============================================================================
// Subsystem 2: ieee1735_noleak_vpi_wave (4 regimes)
// =============================================================================

TEST(SvppIpProtectDpiCosimTest, IpProtectNoLeakVpiWave_FunctionalBaseline) {
  constexpr std::string_view kIp = R"sv(
module cipher_core(input logic [7:0] din, output logic [7:0] out_data);
  logic [7:0] cipher_hidden_reg = 8'hC3;
  logic [7:0] internal_mem[0:1];
  always_comb begin
    internal_mem[0] = din ^ cipher_hidden_reg;
    out_data = internal_mem[0];
  end
endmodule
)sv";
  frontend::IpEncryptOptions enc;
  enc.key_bytes = {9, 8, 7, 6, 5, 4, 3, 2, 1, 0, 1, 2, 3, 4, 5, 6};
  enc.rights.allow_waveform = false;
  enc.rights.allow_vpi = false;
  enc.rights.allow_debug = false;
  enc.rights.viewport_signals = {"out_data"};
  auto env = frontend::EncryptEnvelope1735(kIp, enc);
  ASSERT_TRUE(env.has_value());

  const std::string sv = *env + R"sv(
module top;
  logic [7:0] din = 8'h0F;
  wire [7:0] dout;
  cipher_core u_ip(.din(din), .out_data(dout));
  initial begin
    #5 din = 8'hF0;
    #5 $finish;
  end
endmodule
)sv";
  frontend::IpKeyStore ks;
  ks.AddKey(enc.key_owner, enc.key_name, enc.key_bytes);
  frontend::CompileOptions copts;
  copts.ip_key_resolver = ks.AsResolver();
  auto design = frontend::CompileString("noleak.sv", sv, copts);
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  const auto tmp = MakeTempDir("ip_noleak_base");
  const auto vcd_p = tmp / "out.vcd";
  const auto fst_p = tmp / "out.fst";

  sim::RunOptions ropts;
  ropts.vcd_path = vcd_p;
  sim::Kernel kernel(*design, ropts);
  wavedb::WaveDb wdb;
  wavedb::WaveDbRecorder wrec(wdb, *design);
  wavedb::FstWriter fst_w;
  ASSERT_TRUE(fst_w.Open(fst_p, *design).has_value());
  wavedb::FstRecorder frec(fst_w, *design, &wrec);
  wrec.CaptureInitial(kernel.State());
  frec.CaptureInitial(kernel.State());
  kernel.SetPhaseHook(&frec);

  auto rr = kernel.Run();
  ASSERT_TRUE(rr.has_value()) << rr.error().Format();
  ASSERT_TRUE(fst_w.Close().has_value());

  // Functional accuracy preserved: 0xF0 ^ 0xC3 = 0x33.
  const auto dout_id = design->FindSignal("top.dout");
  ASSERT_TRUE(dout_id.has_value());
  EXPECT_EQ(kernel.State().ReadEffective(*dout_id)->ToU64(), 0x33u);

  // VCD must NOT contain protected internal signal/array names!
  const std::string vcd_txt = ReadWholeFile(vcd_p);
  EXPECT_EQ(vcd_txt.find("cipher_hidden_reg"), std::string::npos);
  EXPECT_EQ(vcd_txt.find("internal_mem"), std::string::npos);
  EXPECT_NE(vcd_txt.find("out_data"), std::string::npos);

  // Reloaded FST must NOT contain protected internals!
  auto loaded_fst = wavedb::WaveDb::LoadFst(fst_p);
  ASSERT_TRUE(loaded_fst.has_value()) << loaded_fst.error().Format();
  EXPECT_FALSE(loaded_fst->FindSignal("top.u_ip.cipher_hidden_reg").has_value());
  EXPECT_TRUE(loaded_fst->FindSignal("top.u_ip.out_data").has_value());

  // VPI must refuse protected internal signals while allowing viewport port `out_data`.
  vpi::VpiSession vpi_sess(*design, kernel);
  EXPECT_EQ(vpi_handle_by_name(const_cast<char*>("top.u_ip.cipher_hidden_reg"), nullptr), nullptr);
  EXPECT_EQ(vpi_handle_by_name(const_cast<char*>("top.u_ip.internal_mem"), nullptr), nullptr);
  vpiHandle vp_h = vpi_handle_by_name(const_cast<char*>("top.u_ip.out_data"), nullptr);
  ASSERT_NE(vp_h, nullptr);
  s_vpi_value v{};
  v.format = vpiIntVal;
  vpi_get_value(vp_h, &v);
  EXPECT_EQ(v.value.integer, 0x33);
}

TEST(SvppIpProtectDpiCosimTest, IpProtectNoLeakVpiWave_HighFanoutScale) {
  constexpr std::string_view kNested = R"sv(
module inner_secret(input logic [7:0] a, output logic [7:0] y);
  logic [7:0] deep_vault_reg = 8'h33;
  assign y = a ^ deep_vault_reg;
endmodule
module outer_secret(input logic [7:0] a, output logic [7:0] out_y);
  wire [7:0] t0, t1, t2, t3;
  inner_secret s0(a, t0);
  inner_secret s1(t0, t1);
  inner_secret s2(t1, t2);
  inner_secret s3(t2, t3);
  assign out_y = t3 + 8'd1;
endmodule
)sv";
  frontend::IpEncryptOptions enc;
  enc.key_bytes = {1, 3, 5, 7, 9, 11, 13, 15, 2, 4, 6, 8, 10, 12, 14, 16};
  enc.rights.viewport_signals = {"out_y"};
  auto env = frontend::EncryptEnvelope1735(kNested, enc);
  ASSERT_TRUE(env.has_value());

  const std::string sv = *env + R"sv(
module top;
  logic [7:0] a = 8'h40;
  wire [7:0] y;
  outer_secret u_ip(.a(a), .out_y(y));
  initial begin #2; $finish; end
endmodule
)sv";
  frontend::IpKeyStore ks;
  ks.AddKey(enc.key_owner, enc.key_name, enc.key_bytes);
  frontend::CompileOptions copts;
  copts.ip_key_resolver = ks.AsResolver();
  auto design = frontend::CompileString("nested_ip.sv", sv, copts);
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  const auto vcd_p = MakeTempDir("ip_noleak_scale") / "nested.vcd";
  sim::RunOptions ropts;
  ropts.vcd_path = vcd_p;
  sim::Kernel kernel(*design, ropts);
  ASSERT_TRUE(kernel.Run().has_value());
  EXPECT_EQ(kernel.State().ReadEffective(*design->FindSignal("top.y"))->ToU64(), 0x41u);

  const std::string vcd_txt = ReadWholeFile(vcd_p);
  EXPECT_EQ(vcd_txt.find("deep_vault_reg"), std::string::npos);

  vpi::VpiSession vpi_sess(*design, kernel);
  EXPECT_EQ(vpi_handle_by_name(const_cast<char*>("top.u_ip.s0.deep_vault_reg"), nullptr), nullptr);
  EXPECT_EQ(vpi_handle_by_name(const_cast<char*>("top.u_ip.s3"), nullptr), nullptr);
  EXPECT_NE(vpi_handle_by_name(const_cast<char*>("top.u_ip.out_y"), nullptr), nullptr);
}

TEST(SvppIpProtectDpiCosimTest, IpProtectNoLeakVpiWave_ErrorIsolationSecurity) {
  constexpr std::string_view kIp = R"sv(
module locked_ip(input logic [7:0] a, output logic [7:0] y);
  logic [7:0] priv_state = 8'hXX;
  assign y = a;
endmodule
)sv";
  frontend::IpEncryptOptions enc;
  enc.key_bytes = {5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5};
  enc.rights.allow_debug = false;
  enc.rights.allow_vpi = false;
  enc.rights.allow_waveform = false;
  auto env = frontend::EncryptEnvelope1735(kIp, enc);
  ASSERT_TRUE(env.has_value());

  const std::string sv = *env + R"sv(
module top;
  logic [7:0] a = 8'h12;
  wire [7:0] y;
  locked_ip u_ip(a, y);
  initial begin #1; $finish; end
endmodule
)sv";
  frontend::IpKeyStore ks;
  ks.AddKey(enc.key_owner, enc.key_name, enc.key_bytes);
  frontend::CompileOptions copts;
  copts.ip_key_resolver = ks.AsResolver();
  auto design = frontend::CompileString("locked_ip.sv", sv, copts);
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  sim::Kernel kernel(*design);
  wavedb::WaveDb wdb;
  wavedb::WaveDbRecorder rec(wdb, *design);
  kernel.SetPhaseHook(&rec);
  ASSERT_TRUE(kernel.Run().has_value());

  EXPECT_FALSE(kernel.ForceSignal("top.u_ip.priv_state", Logic4::FromU64(8, 0)).has_value());
  EXPECT_FALSE(kernel.DepositSignal("top.u_ip.priv_state", Logic4::FromU64(8, 0)).has_value());
  EXPECT_FALSE(kernel.Debugger().AddWatchpoint(*design, "top.u_ip.priv_state").has_value());

  const auto conn = kernel.TraceSignalDriversAndLoads("top.u_ip.priv_state");
  EXPECT_TRUE(conn.protected_redacted);
  EXPECT_EQ(conn.current_value, "<protected>");

  const auto xpkt = wdb.FindXOrigin("top.u_ip.priv_state", 1);
  EXPECT_FALSE(xpkt.x_origin_signal.has_value());
}

TEST(SvppIpProtectDpiCosimTest, IpProtectNoLeakVpiWave_MultiDomainCosim) {
  constexpr std::string_view kIp = R"sv(
module rnm_enc(input logic [7:0] code, output logic [7:0] vp_out);
  logic [7:0] secret_lut_reg = 8'h05;
  assign vp_out = code + secret_lut_reg;
endmodule
)sv";
  frontend::IpEncryptOptions enc;
  enc.key_bytes = {7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7};
  enc.rights.viewport_signals = {"vp_out"};
  auto env = frontend::EncryptEnvelope1735(kIp, enc);
  ASSERT_TRUE(env.has_value());

  const std::string sv = *env + R"sv(
module top;
  logic [7:0] code = 8'd10;
  wire [7:0] vp_out;
  real analog_v = 1.25;
  rnm_enc u_ip(.code(code), .vp_out(vp_out));
  initial begin #5 code = 8'd20; analog_v = 2.5; #5 $finish; end
endmodule
)sv";
  frontend::IpKeyStore ks;
  ks.AddKey(enc.key_owner, enc.key_name, enc.key_bytes);
  frontend::CompileOptions copts;
  copts.ip_key_resolver = ks.AsResolver();
  auto design = frontend::CompileString("ip_multi_domain.sv", sv, copts);
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  SimpleScAdapter sc_dom;
  sc_dom.on_settle = [](uint64_t, SimpleScAdapter& self) {
    self.out_ports["vp_out"] =
        Logic4::FromU64(8, (self.in_ports["code"].ToU64().value_or(0) + 5u) & 0xFFu);
  };
  sc::CosimCoordinator coord(
      *design, sc_dom,
      {
          {.sv_path = "top.code", .sc_port = "code", .width = 8, .sv_to_sc = true},
          {.sv_path = "top.vp_out", .sc_port = "vp_out", .width = 8, .sv_to_sc = false},
          {.sv_path = "top.analog_v",
           .sc_port = "analog_v",
           .width = 64,
           .sv_to_sc = true,
           .is_real = true},
      });
  auto rep = coord.Run();
  ASSERT_TRUE(rep.has_value()) << rep.error().Format();
  EXPECT_TRUE(rep->equivalent);
  const auto fst_p = MakeTempDir("ip_cosim_noleak") / "cosim.fst";
  ASSERT_TRUE(rep->sv_wavedb.WriteFst(fst_p).has_value());
  auto loaded = wavedb::WaveDb::LoadFst(fst_p);
  ASSERT_TRUE(loaded.has_value());
  EXPECT_FALSE(loaded->FindSignal("top.u_ip.secret_lut_reg").has_value());
}

// =============================================================================
// Subsystem 3: dpi_reentrant_context (4 regimes)
// =============================================================================

TEST(SvppIpProtectDpiCosimTest, DpiReentrantContext_FunctionalBaseline) {
  constexpr std::string_view kSv = R"sv(
module node #(parameter int ID = 0);
  int val;
  initial val = ID * 10;

  import "DPI-C" context function int c_nested_hop(input int depth);

  export "DPI-C" function sv_step;
  function int sv_step(input int depth);
    val = val + 1;
    if (depth > 0) begin
      return val + c_nested_hop(depth - 1);
    end
    return val;
  endfunction
endmodule

module top;
  node #(1) u0();
  node #(2) u1();
  int res;
  initial begin
    #1;
    res = u0.c_nested_hop(2);
    $display("REENTRANT res=%0d u0=%0d u1=%0d", res, u0.val, u1.val);
    $finish;
  end
endmodule
)sv";

  auto design = frontend::CompileString("dpi_reentrant.sv", std::string(kSv));
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  sim::Kernel kernel(*design);
  dpi::DpiRuntime dpi;
  std::vector<std::string> observed_scopes;
  dpi.RegisterBuiltinHandler(
      "c_nested_hop",
      [&](std::string_view, std::vector<sim::DpiArgVal>& args) -> Result<sim::DpiArgVal> {
        const svScope entry_scope = svGetScope();
        const std::string entry_name = svGetNameFromScope(entry_scope);
        observed_scopes.push_back(entry_name);

        const int depth = static_cast<int>(args[0].bits.ToU64().value_or(0));
        const char* target = (entry_name == "top.u0") ? "top.u1" : "top.u0";
        const svScope tgt_scope = svGetScopeFromName(target);
        EXPECT_NE(tgt_scope, nullptr);

        svSetScope(tgt_scope);
        int64_t in_a[1] = {depth};
        int64_t ret_v = 0;
        const int rc = svpp_dpi_invoke_export_args("sv_step", 1, in_a, nullptr, &ret_v);
        EXPECT_EQ(rc, 0);
        // Verify svGetScope() is still tgt_scope right after returning from nested SV->C->SV!
        EXPECT_EQ(svGetScope(), tgt_scope);
        svSetScope(entry_scope);
        EXPECT_EQ(svGetScope(), entry_scope);

        return sim::DpiArgVal{.bits = Logic4::FromI64(32, ret_v, true)};
      });
  dpi.Attach(*design, kernel);

  auto rr = kernel.Run();
  ASSERT_TRUE(rr.has_value()) << rr.error().Format();
  ASSERT_GE(observed_scopes.size(), 3u);
  EXPECT_EQ(observed_scopes[0], "top.u0");
  EXPECT_EQ(observed_scopes[1], "top.u1");
  EXPECT_EQ(observed_scopes[2], "top.u0");
}

TEST(SvppIpProtectDpiCosimTest, DpiReentrantContext_HighFanoutScale) {
  std::string sv = R"sv(
module worker #(parameter int W = 0);
  int hits = 0;
  import "DPI-C" context function int c_touch(input int iter);
  export "DPI-C" function sv_bump;
  function int sv_bump(input int inc);
    hits = hits + inc;
    return hits;
  endfunction
endmodule
module top;
  worker #(0) w0(); worker #(1) w1(); worker #(2) w2(); worker #(3) w3();
  int total = 0;
  initial begin
    for (int i = 0; i < 32; i = i + 1) begin
      total = total + w0.c_touch(i) + w1.c_touch(i) + w2.c_touch(i) + w3.c_touch(i);
    end
    $display("HITS=%0d,%0d,%0d,%0d", w0.hits, w1.hits, w2.hits, w3.hits);
    $finish;
  end
endmodule
)sv";
  auto design = frontend::CompileString("dpi_scale.sv", sv);
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  sim::Kernel kernel(*design);
  dpi::DpiRuntime dpi;
  int user_key = 0;
  std::unordered_map<svScope, int> counters;
  dpi.RegisterBuiltinHandler(
      "c_touch", [&](std::string_view, std::vector<sim::DpiArgVal>&) -> Result<sim::DpiArgVal> {
        svScope sc = svGetScope();
        EXPECT_NE(sc, nullptr);
        int& ctr = counters[sc];
        ++ctr;
        EXPECT_EQ(svPutUserData(sc, &user_key, &ctr), 0);
        EXPECT_EQ(svGetUserData(sc, &user_key), &ctr);
        const int64_t r = svpp_dpi_invoke_export("sv_bump", 1);
        EXPECT_EQ(svGetScope(), sc);
        return sim::DpiArgVal{.bits = Logic4::FromI64(32, r, true)};
      });
  dpi.Attach(*design, kernel);

  auto rr = kernel.Run();
  ASSERT_TRUE(rr.has_value()) << rr.error().Format();
  EXPECT_NE(rr->stdout_text.find("HITS=32,32,32,32"), std::string::npos) << rr->stdout_text;
}

TEST(SvppIpProtectDpiCosimTest, DpiReentrantContext_ErrorIsolationSecurity) {
  constexpr std::string_view kSv = R"sv(
module top;
  import "DPI-C" context function int c_recurse(input int n);
  export "DPI-C" function sv_ping;
  function int sv_ping(input int n);
    return c_recurse(n + 1);
  endfunction
  initial begin
    int r;
    r = c_recurse(0);
    $finish;
  end
endmodule
)sv";
  auto design = frontend::CompileString("dpi_rec_err.sv", std::string(kSv));
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  sim::RunOptions ropts;
  ropts.max_recursion_depth = 16;
  sim::Kernel kernel(*design, ropts);
  dpi::DpiRuntime dpi;
  dpi.RegisterBuiltinHandler(
      "c_recurse",
      [](std::string_view, std::vector<sim::DpiArgVal>& args) -> Result<sim::DpiArgVal> {
        // Unknown export must fail cleanly without corrupting scope.
        const svScope before = svGetScope();
        int64_t dummy = 0;
        EXPECT_EQ(svpp_dpi_invoke_export_args("nonexistent_export", 0, nullptr, nullptr, &dummy),
                  -1);
        EXPECT_EQ(svGetScope(), before);

        const int64_t n = static_cast<int64_t>(args[0].bits.ToU64().value_or(0));
        int64_t ret = 0;
        const int rc = svpp_dpi_invoke_export_args("sv_ping", 1, &n, nullptr, &ret);
        if (rc != 0) {
          return std::unexpected(Error::Make(ErrorCode::kRuntime, "recursion depth limit hit"));
        }
        return sim::DpiArgVal{.bits = Logic4::FromI64(32, ret, true)};
      });
  dpi.Attach(*design, kernel);

  auto rr = kernel.Run();
  EXPECT_FALSE(rr.has_value());
}

TEST(SvppIpProtectDpiCosimTest, DpiReentrantContext_MultiDomainCosim) {
  constexpr std::string_view kSv = R"sv(
module top;
  logic [7:0] x = 8'd0;
  logic [7:0] y = 8'd0;
  import "DPI-C" context function int c_eval(input int v);
  export "DPI-C" function sv_double;
  function int sv_double(input int v);
    return v * 2;
  endfunction
  always @(x) y = c_eval(x);
  initial begin
    #5 x = 8'd3;
    #5 x = 8'd9;
    #5 $finish;
  end
endmodule
)sv";
  auto design = frontend::CompileString("dpi_sc_cosim.sv", std::string(kSv));
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  // Direct Kernel + DPI + SC lockstep verification.
  sim::Kernel kernel(*design);
  dpi::DpiRuntime dpi;
  dpi.RegisterBuiltinHandler(
      "c_eval", [](std::string_view, std::vector<sim::DpiArgVal>& args) -> Result<sim::DpiArgVal> {
        const int64_t v = static_cast<int64_t>(args[0].bits.ToU64().value_or(0));
        return sim::DpiArgVal{
            .bits = Logic4::FromI64(32, svpp_dpi_invoke_export("sv_double", v) + 1, true)};
      });
  dpi.Attach(*design, kernel);
  ASSERT_TRUE(kernel.Run().has_value());
  EXPECT_EQ(kernel.State().ReadEffective(*design->FindSignal("top.y"))->ToU64(), 19u);
}

// =============================================================================
// Subsystem 4: dpi_openarray_logicvec (4 regimes)
// =============================================================================

TEST(SvppIpProtectDpiCosimTest, DpiOpenArrayLogicVec_FunctionalBaseline) {
  constexpr std::string_view kSv = R"sv(
module top;
  import "DPI-C" function int c_check_2d_3d(
      inout logic [7:0] mat[][], inout logic [15:0] cube[][][]);
  logic [7:0] mat[0:1][3:0];
  logic [15:0] cube[0:1][0:1][0:1];
  int ok;
  initial begin
    mat[0][3] = 8'b1010_xz01;
    mat[1][0] = 8'b01zx_1100;
    cube[1][0][1] = 16'hA5xZ;
    ok = c_check_2d_3d(mat, cube);
    $display("OA ok=%0d m03=%b c101=%b", ok, mat[0][3], cube[1][0][1]);
    $finish;
  end
endmodule
)sv";
  auto design = frontend::CompileString("dpi_oa_2d3d.sv", std::string(kSv));
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  sim::Kernel kernel(*design);
  dpi::DpiRuntime dpi;
  dpi.RegisterBuiltinHandler(
      "c_check_2d_3d",
      [](std::string_view, std::vector<sim::DpiArgVal>& args) -> Result<sim::DpiArgVal> {
        EXPECT_TRUE(args[0].is_open_array);
        EXPECT_TRUE(args[1].is_open_array);
        dpi::ScopedOpenArrayHandle h2(args[0].open_array);
        dpi::ScopedOpenArrayHandle h3(args[1].open_array);
        svOpenArrayHandle m = h2.Handle();
        svOpenArrayHandle c = h3.Handle();

        // Exercise IEEE 1800 §35.5.6.1 multi-dimensional open-array C ABI directly!
        EXPECT_EQ(svDimensions(m), 2);
        EXPECT_EQ(svLeft(m, 1), 0);
        EXPECT_EQ(svRight(m, 1), 1);
        EXPECT_EQ(svLow(m, 1), 0);
        EXPECT_EQ(svHigh(m, 1), 1);
        EXPECT_EQ(svSize(m, 1), 2);
        EXPECT_EQ(svLeft(m, 2), 3);
        EXPECT_EQ(svRight(m, 2), 0);
        EXPECT_EQ(svLow(m, 2), 0);
        EXPECT_EQ(svHigh(m, 2), 3);
        EXPECT_EQ(svSize(m, 2), 4);
        EXPECT_NE(svGetArrElemPtr(m, 0, 3), nullptr);
        EXPECT_EQ(svGetArrElemPtr(m, 0, 3), svGetArrElemPtr2(m, 0, 3));
        EXPECT_EQ(svGetArrElemPtr2(m, 99, 0), nullptr);

        svLogicVecVal v0{};
        svGetLogicArrElem2VecVal(&v0, m, 0, 3);
        EXPECT_EQ(svGetBitselLogic(&v0, 3), sv_x);
        EXPECT_EQ(svGetBitselLogic(&v0, 2), sv_z);
        svPutBitselLogic(&v0, 0, sv_z);
        svPutLogicArrElem2VecVal(m, &v0, 0, 3);
        h2.CopyBackTo(args[0].open_array);

        EXPECT_EQ(svDimensions(c), 3);
        EXPECT_EQ(svSize(c, 1), 2);
        EXPECT_EQ(svSize(c, 2), 2);
        EXPECT_EQ(svSize(c, 3), 2);
        EXPECT_NE(svGetArrElemPtr3(c, 1, 0, 1), nullptr);
        EXPECT_EQ(svGetArrElemPtr(c, 1, 0, 1), svGetArrElemPtr3(c, 1, 0, 1));
        EXPECT_EQ(svGetArrElemPtr3(c, 1, 0, 9), nullptr);

        svLogicVecVal vc{};
        svGetLogicArrElem3VecVal(&vc, c, 1, 0, 1);
        svPutBitselLogic(&vc, 15, sv_x);
        svPutLogicArrElem3VecVal(c, &vc, 1, 0, 1);
        h3.CopyBackTo(args[1].open_array);
        return sim::DpiArgVal{.bits = Logic4::FromI64(32, 1, true)};
      });
  dpi.Attach(*design, kernel);

  auto rr = kernel.Run();
  ASSERT_TRUE(rr.has_value()) << rr.error().Format();
  EXPECT_NE(rr->stdout_text.find("OA ok=1 m03=1010xz0z"), std::string::npos) << rr->stdout_text;
}

TEST(SvppIpProtectDpiCosimTest, DpiOpenArrayLogicVec_HighFanoutScale) {
  constexpr std::string_view kSv = R"sv(
module top;
  import "DPI-C" function int c_wide_scale(inout logic [95:0] wide_arr[], inout int dyn[]);
  logic [95:0] wide_arr[0:63];
  int dyn[];
  int chk;
  initial begin
    dyn = new[256];
    for (int i = 0; i < 64; i = i + 1) wide_arr[i] = {32'hDEAD_BEEF, 32'hXXXX_ZZZZ, i};
    for (int j = 0; j < 256; j = j + 1) dyn[j] = j;
    chk = c_wide_scale(wide_arr, dyn);
    $display("SCALE chk=%0d d255=%0d", chk, dyn[255]);
    $finish;
  end
endmodule
)sv";
  auto design = frontend::CompileString("dpi_wide_scale.sv", std::string(kSv));
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  sim::Kernel kernel(*design);
  dpi::DpiRuntime dpi;
  dpi.RegisterBuiltinHandler(
      "c_wide_scale",
      [](std::string_view, std::vector<sim::DpiArgVal>& args) -> Result<sim::DpiArgVal> {
        EXPECT_EQ(args[0].open_array.elements.size(), 64u);
        EXPECT_EQ(args[1].open_array.elements.size(), 256u);
        for (size_t i = 0; i < 64u; ++i) {
          auto lv = dpi::Logic4ToSvLogicVec(args[0].open_array.elements[i]);
          EXPECT_EQ(lv.size(), 3u);
          EXPECT_EQ(svGetBitselLogic(lv.data(), 32), sv_z);
          EXPECT_EQ(svGetBitselLogic(lv.data(), 48), sv_x);
          args[0].open_array.elements[i] = dpi::SvLogicVecToLogic4(lv.data(), 96, false);
        }
        for (size_t j = 0; j < 256u; ++j) {
          const int64_t v =
              static_cast<int64_t>(args[1].open_array.elements[j].ToU64().value_or(0));
          args[1].open_array.elements[j] = Logic4::FromI64(32, v * 2 + 1, true);
        }
        return sim::DpiArgVal{.bits = Logic4::FromI64(32, 64, true)};
      });
  dpi.Attach(*design, kernel);

  auto rr = kernel.Run();
  ASSERT_TRUE(rr.has_value()) << rr.error().Format();
  EXPECT_NE(rr->stdout_text.find("SCALE chk=64 d255=511"), std::string::npos) << rr->stdout_text;
}

TEST(SvppIpProtectDpiCosimTest, DpiOpenArrayLogicVec_ErrorIsolationSecurity) {
  // Null handles and out-of-bounds indices must safely return 0 / nullptr with zero UB.
  EXPECT_EQ(svDimensions(nullptr), 0);
  EXPECT_EQ(svLeft(nullptr, 1), 0);
  EXPECT_EQ(svRight(nullptr, 1), 0);
  EXPECT_EQ(svLow(nullptr, 1), 0);
  EXPECT_EQ(svHigh(nullptr, 1), 0);
  EXPECT_EQ(svSize(nullptr, 1), 0);
  EXPECT_EQ(svGetArrayPtr(nullptr), nullptr);
  EXPECT_EQ(svGetArrElemPtr1(nullptr, 0), nullptr);
  EXPECT_EQ(svGetArrElemPtr2(nullptr, 0, 0), nullptr);
  EXPECT_EQ(svGetArrElemPtr3(nullptr, 0, 0, 0), nullptr);
  EXPECT_EQ(svGetArrElemPtr(nullptr, 0), nullptr);

  svLogicVecVal v{.aval = 0, .bval = 0};
  svPutLogicArrElem2VecVal(nullptr, &v, 0, 0);
  svGetLogicArrElem2VecVal(&v, nullptr, 0, 0);
  svPutLogicArrElem3VecVal(nullptr, &v, 0, 0, 0);
  svGetLogicArrElem3VecVal(&v, nullptr, 0, 0, 0);
  svPutLogicArrElemVecVal(nullptr, &v, 0);
  svGetLogicArrElemVecVal(&v, nullptr, 0);
  SUCCEED();
}

TEST(SvppIpProtectDpiCosimTest, DpiOpenArrayLogicVec_MultiDomainCosim) {
  // Round-trip 4-state vector across SV Logic4 -> DPI svLogicVecVal -> SC sc_lv -> VHDL std_logic.
  const auto orig = Logic4::ParseSvLiteral("16'b10xz_01zx_1100_xz10");
  ASSERT_TRUE(orig.has_value());
  const auto dpi_vec = dpi::Logic4ToSvLogicVec(*orig);
  const Logic4 back_dpi = dpi::SvLogicVecToLogic4(dpi_vec.data(), 16, false);
  EXPECT_EQ(back_dpi, *orig);

  const sc::ScLvWords sc_lv = sc::Logic4ToScLv(back_dpi);
  const Logic4 back_sc = sc::ScLvToLogic4(sc_lv, false);
  EXPECT_EQ(back_sc, *orig);

  const auto vhdl_vec = sc::Logic4ToVhdlStdLogicVec(back_sc);
  const Logic4 back_vhdl = sc::VhdlStdLogicVecToLogic4(vhdl_vec, false);
  EXPECT_EQ(back_vhdl, *orig);
}

// =============================================================================
// Subsystem 5: mixed_lang_delta_sync (4 regimes)
// =============================================================================

TEST(SvppIpProtectDpiCosimTest, MixedLangDeltaSync_FunctionalBaseline) {
  // Zero-time delta-cycle handshake: SV drives req -> SC responds ack at SAME timestamp t ->
  // SV combinational `done = req & ack` updates in the next delta cycle at the EXACT SAME t!
  constexpr std::string_view kSv = R"sv(
module top;
  logic [7:0] req = 8'd0;
  logic [7:0] ack = 8'd0;
  logic [7:0] done;
  typedef struct packed { logic [3:0] hi; logic [3:0] lo; } pkt_t;
  pkt_t p = '{hi: 4'hA, lo: 4'h5};
  assign done = req + ack;
  initial begin
    #10 req = 8'd5;
    #10 req = 8'd12;
    #10 $finish;
  end
endmodule
)sv";
  auto design = frontend::CompileString("delta_sync.sv", std::string(kSv));
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  SimpleScAdapter sc_dom;
  sc_dom.on_settle = [](uint64_t, SimpleScAdapter& self) {
    const uint64_t r = self.in_ports["req"].ToU64().value_or(0);
    self.out_ports["ack"] = Logic4::FromU64(8, r * 2u);
  };
  sc::CosimCoordinator coord(
      *design, sc_dom,
      {
          {.sv_path = "top.req", .sc_port = "req", .width = 8, .sv_to_sc = true},
          {.sv_path = "top.ack", .sc_port = "ack", .width = 8, .sv_to_sc = false, .drive_sv = true},
      });
  auto rep = coord.Run();
  ASSERT_TRUE(rep.has_value()) << rep.error().Format();
  EXPECT_GE(rep->cosim_delta_cycles, 2u);
  // At t=10 (same timestamp!), req=5 -> ack=10 -> done=15!
  const auto done_t10 = rep->sv_wavedb.ValueAtPath("top.done", 10);
  ASSERT_TRUE(done_t10.has_value());
  EXPECT_EQ(done_t10->value.ToU64(), 15u);
  const auto done_t20 = rep->sv_wavedb.ValueAtPath("top.done", 20);
  ASSERT_TRUE(done_t20.has_value());
  EXPECT_EQ(done_t20->value.ToU64(), 36u);

  // Verify VHDL 9-state std_logic collapse & packed struct boundary marshaling.
  const Logic4 v9 = sc::VhdlStdLogicStringToLogic4("UX01ZWLH-");
  EXPECT_EQ(v9.FormatCompactSv(), "9'bxx01zx01x");
  const auto pid = design->FindSignal("top.p");
  ASSERT_TRUE(pid.has_value());
  const auto fields =
      sc::UnpackStructSignal(design->signals[pid->Index()], Logic4::FromU64(8, 0xA5));
  ASSERT_EQ(fields.size(), 2u);
  EXPECT_EQ(sc::PackStructSignal(design->signals[pid->Index()], fields).ToU64(), 0xA5u);
}

TEST(SvppIpProtectDpiCosimTest, MixedLangDeltaSync_HighFanoutScale) {
  std::string sv = "module top;\n  logic clk = 0;\n  always #5 clk = ~clk;\n";
  for (int i = 0; i < 16; ++i) {
    sv += "  logic [7:0] s_in_" + std::to_string(i) + " = 8'd" + std::to_string(i) + ";\n";
    sv += "  logic [7:0] s_out_" + std::to_string(i) + " = 8'd0;\n";
    sv += "  always @(posedge clk) s_in_" + std::to_string(i) + " <= s_in_" + std::to_string(i) +
          " + 8'd1;\n";
  }
  sv += "  initial begin #200; $finish; end\nendmodule\n";

  auto design = frontend::CompileString("cosim_scale.sv", sv);
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  auto run_mode = [&](sim::BackendKind bk) {
    SimpleScAdapter dom;
    dom.on_settle = [](uint64_t, SimpleScAdapter& self) {
      for (int i = 0; i < 16; ++i) {
        const auto k = "in_" + std::to_string(i);
        const uint64_t v = self.in_ports[k].ToU64().value_or(0);
        self.out_ports["out_" + std::to_string(i)] = Logic4::FromU64(8, (v ^ 0x5Au) & 0xFFu);
      }
    };
    std::vector<sc::PortBinding> binds;
    for (int i = 0; i < 16; ++i) {
      binds.push_back({.sv_path = "top.s_in_" + std::to_string(i),
                       .sc_port = "in_" + std::to_string(i),
                       .width = 8,
                       .sv_to_sc = true});
      binds.push_back({.sv_path = "top.s_out_" + std::to_string(i),
                       .sc_port = "out_" + std::to_string(i),
                       .width = 8,
                       .sv_to_sc = false,
                       .drive_sv = true});
    }
    sc::CosimCoordinator coord(*design, dom, std::move(binds));
    sim::RunOptions ro;
    ro.backend = bk;
    ro.threads = 2;
    return coord.Run(ro);
  };

  auto r_scalar = run_mode(sim::BackendKind::kCpuScalar);
  auto r_par = run_mode(sim::BackendKind::kCpuParallel);
  ASSERT_TRUE(r_scalar.has_value()) << r_scalar.error().Format();
  ASSERT_TRUE(r_par.has_value()) << r_par.error().Format();
  EXPECT_TRUE(r_scalar->equivalent);
  EXPECT_TRUE(r_par->equivalent);
  EXPECT_EQ(r_scalar->cosim_delta_cycles, r_par->cosim_delta_cycles);
}

TEST(SvppIpProtectDpiCosimTest, MixedLangDeltaSync_ErrorIsolationSecurity) {
  // 1. XGuard strict error on 4-state X crossing 2-state SC port.
  constexpr std::string_view kSvX = R"sv(
module top;
  logic [7:0] bus = 8'b1010_xxxx;
  initial begin #5 $finish; end
endmodule
)sv";
  auto d_x = frontend::CompileString("xguard_err.sv", std::string(kSvX));
  ASSERT_TRUE(d_x.has_value());
  SimpleScAdapter sc1;
  sc::CosimCoordinator c1(*d_x, sc1,
                          {{.sv_path = "top.bus",
                            .sc_port = "bus",
                            .width = 8,
                            .sv_to_sc = true,
                            .sc_is_2state = true}},
                          sc::XGuardMode::kStrictError);
  auto r1 = c1.Run();
  EXPECT_FALSE(r1.has_value());

  // 2. Zero-delay cross-domain combinational oscillation triggers watchdog cleanly.
  constexpr std::string_view kSvOsc = R"sv(
module top;
  logic [7:0] a = 8'd0;
  logic [7:0] b = 8'd0;
  always @(b) a = b + 8'd1;
  initial begin #10 $finish; end
endmodule
)sv";
  auto d_osc = frontend::CompileString("cosim_osc.sv", std::string(kSvOsc));
  ASSERT_TRUE(d_osc.has_value());
  SimpleScAdapter sc2;
  sc2.on_settle = [](uint64_t, SimpleScAdapter& self) {
    self.out_ports["b"] = Logic4::FromU64(8, (self.in_ports["a"].ToU64().value_or(0) + 1u) & 0xFFu);
  };
  sc::CosimCoordinator c2(
      *d_osc, sc2,
      {
          {.sv_path = "top.a", .sc_port = "a", .width = 8, .sv_to_sc = true},
          {.sv_path = "top.b", .sc_port = "b", .width = 8, .sv_to_sc = false, .drive_sv = true},
      });
  c2.SetMaxCosimDeltasPerTime(16);
  auto r2 = c2.Run();
  EXPECT_FALSE(r2.has_value());
  EXPECT_EQ(r2.error().code, ErrorCode::kWatchdogTimeout);
}

TEST(SvppIpProtectDpiCosimTest, MixedLangDeltaSync_MultiDomainCosim) {
  // 4-domain lockstep: SV RTL + SystemC (dom 0) + VHDL std_logic (dom 1) + RNM real (dom 2).
  constexpr std::string_view kSv = R"sv(
module top;
  logic [7:0] sv_cmd = 8'd4;
  logic [7:0] sc_resp = 8'd0;
  logic [7:0] vhdl_bus = 8'd0;
  real rnm_vin = 1.5;
  real rnm_vout = 0.0;
  initial begin
    #10 sv_cmd = 8'd8; rnm_vin = 2.25;
    #10 $finish;
  end
endmodule
)sv";
  auto design = frontend::CompileString("four_domain.sv", std::string(kSv));
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  SimpleScAdapter sc_dom;
  sc_dom.on_settle = [](uint64_t, SimpleScAdapter& self) {
    self.out_ports["resp"] = Logic4::FromU64(8, self.in_ports["cmd"].ToU64().value_or(0) + 10u);
  };

  SimpleScAdapter vhdl_dom;
  vhdl_dom.on_settle = [](uint64_t, SimpleScAdapter& self) {
    // VHDL domain receives `cmd`, maps through IEEE 1164 `std_logic`, and drives `vhdl_bus`.
    const auto slv = sc::Logic4ToVhdlStdLogicVec(self.in_ports["cmd"]);
    const Logic4 back = sc::VhdlStdLogicVecToLogic4(slv);
    self.out_ports["bus"] = Logic4::FromU64(8, back.ToU64().value_or(0) * 3u);
  };
  vhdl_dom.on_next_event = [](uint64_t t) -> std::optional<uint64_t> {
    return (t < 15u) ? std::optional<uint64_t>(15u) : std::nullopt;
  };

  SimpleScAdapter rnm_dom;
  rnm_dom.on_settle = [](uint64_t, SimpleScAdapter& self) {
    self.out_reals["vout"] = self.in_reals["vin"] * 2.0;
  };

  sc::CosimCoordinator coord(
      *design, sc_dom,
      {
          {.sv_path = "top.sv_cmd", .sc_port = "cmd", .width = 8, .sv_to_sc = true, .domain_id = 0},
          {.sv_path = "top.sc_resp",
           .sc_port = "resp",
           .width = 8,
           .sv_to_sc = false,
           .drive_sv = true,
           .domain_id = 0},
          {.sv_path = "top.sv_cmd", .sc_port = "cmd", .width = 8, .sv_to_sc = true, .domain_id = 1},
          {.sv_path = "top.vhdl_bus",
           .sc_port = "bus",
           .width = 8,
           .sv_to_sc = false,
           .drive_sv = true,
           .domain_id = 1},
          {.sv_path = "top.rnm_vin",
           .sc_port = "vin",
           .width = 64,
           .sv_to_sc = true,
           .is_real = true,
           .domain_id = 2,
           .check_finite_real = true},
          {.sv_path = "top.rnm_vout",
           .sc_port = "vout",
           .width = 64,
           .sv_to_sc = false,
           .drive_sv = true,
           .is_real = true,
           .domain_id = 2},
      });
  EXPECT_EQ(coord.AddDomain(vhdl_dom), 1u);
  EXPECT_EQ(coord.AddDomain(rnm_dom), 2u);

  auto rep = coord.Run();
  ASSERT_TRUE(rep.has_value()) << rep.error().Format();
  EXPECT_TRUE(rep->equivalent);
  EXPECT_EQ(rep->sv_wavedb.ValueAtPath("top.sc_resp", 10)->value.ToU64(), 18u);
  EXPECT_EQ(rep->sv_wavedb.ValueAtPath("top.vhdl_bus", 10)->value.ToU64(), 24u);
  const auto rbits = rep->sv_wavedb.ValueAtPath("top.rnm_vout", 10)->value.ToU64().value_or(0);
  EXPECT_DOUBLE_EQ(std::bit_cast<double>(rbits), 4.5);
}

}  // namespace
