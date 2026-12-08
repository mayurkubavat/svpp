#include <gtest/gtest.h>

#include <bit>
#include <cmath>
#include <filesystem>
#include <string>

#include "svpp/frontend/lower.hpp"
#include "svpp/sc/cosim.hpp"
#include "svpp/sim/kernel.hpp"
#include "svpp/sim/vcd.hpp"
#include "svpp/wavedb/fst.hpp"
#include "svpp/wavedb/wavedb.hpp"

namespace {

using namespace svpp;

TEST(RnmAmsTest, IeeeMathConversionsDistAndDisplayFormatting) {
  const std::string src = R"sv(
`timescale 1ns/1ps
module top;
  real a, b, s, c, e_val, ln_val, p_val, sq_val, hyp_val, rt;
  shortreal sr;
  bit [63:0] rb;
  bit [31:0] srb;
  real r_back, sr_back;
  int seed, u_sum, n_sum, i;
  int rtoi_v;

  initial begin
    a = 1.5;
    b = 2.0;
    s = $sin($asin(0.5));
    c = $cos(0.0);
    e_val = $exp(1.0);
    ln_val = $ln(e_val);
    p_val = 2.0 ** 3.5;
    sq_val = $sqrt(9.0);
    hyp_val = $hypot(3.0, 4.0);
    rb = $realtobits(a);
    r_back = $bitstoreal(rb);
    sr = 2.25;
    srb = $shortrealtobits(sr);
    sr_back = $bitstoshortreal(srb);
    rtoi_v = $rtoi(3.9);
    #1.5;
    rt = $realtime;

    seed = 42;
    u_sum = 0;
    n_sum = 0;
    for (i = 0; i < 16; i = i + 1) begin
      u_sum = u_sum + $dist_uniform(seed, 10, 20);
      n_sum = n_sum + $dist_normal(seed, 100, 5);
    end
    $display("MATH s=%.4f c=%.2f ln=%.3f pow=%.3f sq=%.1f hyp=%.1f rb=%.2f srb=%.2f rt=%.2f rtoi=%0d",
             s, c, ln_val, p_val, sq_val, hyp_val, r_back, sr_back, rt, rtoi_v);
    $display("DIST u_sum=%0d n_sum=%0d seed=%0d", u_sum, n_sum, seed);
    $finish;
  end
endmodule
)sv";

  auto design = frontend::CompileString("rnm_math.sv", src);
  ASSERT_TRUE(design.has_value()) << design.error().message;

  sim::Kernel kernel(*design);
  auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().message;

  const std::string out = res->stdout_text;
  EXPECT_NE(out.find("MATH s=0.5000 c=1.00 ln=1.000 pow=11.314 sq=3.0 hyp=5.0 rb=1.50 srb=2.25 "
                     "rt=1.50 rtoi=3"),
            std::string::npos)
      << "Stdout was:\n"
      << out;
  EXPECT_NE(out.find("DIST u_sum="), std::string::npos);
  // Seed must have been mutated by inout arg0 across 32 distribution calls.
  EXPECT_EQ(out.find("seed=42"), std::string::npos) << "Stdout was:\n" << out;
}

TEST(RnmAmsTest, UserDefinedNettypeSumAndEEnetTheveninResolution) {
  const std::string src = R"sv(
package ee_pkg;
  typedef struct {
    real V;
    real I;
    real R;
  } EEstruct;

  function automatic real real_sum(input real drivers[]);
    real total;
    int i;
    total = 0.0;
    for (i = 0; i < drivers.size(); i = i + 1) begin
      total = total + drivers[i];
    end
    return total;
  endfunction

  function automatic EEstruct EEsum(input EEstruct drivers[]);
    EEstruct out;
    real g_sum, iv_sum, g;
    int i;
    g_sum = 0.0;
    iv_sum = 0.0;
    for (i = 0; i < drivers.size(); i = i + 1) begin
      if (drivers[i].R > 0.0) begin
        g = 1.0 / drivers[i].R;
        g_sum = g_sum + g;
        iv_sum = iv_sum + drivers[i].V * g;
      end
    end
    if (g_sum > 0.0) begin
      out.V = iv_sum / g_sum;
      out.R = 1.0 / g_sum;
    end else begin
      out.V = 0.0;
      out.R = 0.0;
    end
    out.I = 0.0;
    return out;
  endfunction

  nettype real rsum_net with real_sum;
  nettype EEstruct EEnet with EEsum;
endpackage

module top;
  import ee_pkg::*;
  rsum_net curr_bus;
  EEnet vdiv_node;
  real v1, v2;
  real v_meas, r_meas;

  assign curr_bus = v1;
  assign curr_bus = v2;

  // Resistive voltage divider: 3.0V through 100 Ohm + 0.0V through 200 Ohm => V = 2.0V, R = 66.67 Ohm.
  assign vdiv_node = '{V: 3.0, I: 0.0, R: 100.0};
  assign vdiv_node = '{V: 0.0, I: 0.0, R: 200.0};

  initial begin
    v1 = 1.25;
    v2 = 2.75;
    #5;
    v_meas = vdiv_node.V;
    r_meas = vdiv_node.R;
    $display("UDN curr=%.3f V=%.3f R=%.2f", curr_bus, v_meas, r_meas);
    v1 = 4.0;
    #5;
    $display("UDN2 curr=%.3f", curr_bus);
    $finish;
  end
endmodule
)sv";

  auto design = frontend::CompileString("rnm_udn.sv", src);
  ASSERT_TRUE(design.has_value()) << design.error().message;

  sim::Kernel kernel(*design);
  auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().message;

  const std::string out = res->stdout_text;
  EXPECT_NE(out.find("UDN curr=4.000 V=2.000 R=66.67"), std::string::npos) << "Stdout:\n" << out;
  EXPECT_NE(out.find("UDN2 curr=6.750"), std::string::npos) << "Stdout:\n" << out;
}

TEST(RnmAmsTest, NativeRealWaveDbVcdAndFstRoundTrip) {
  const std::string src = R"sv(
module top;
  wreal vout;
  real drive_v;
  assign vout = drive_v;
  initial begin
    drive_v = 0.0;
    #10;
    drive_v = 1.25;
    #10;
    drive_v = 3.3;
    #10;
    $finish;
  end
endmodule
)sv";

  auto design = frontend::CompileString("rnm_wave.sv", src);
  ASSERT_TRUE(design.has_value()) << design.error().message;

  wavedb::WaveDb db;
  wavedb::WaveDbRecorder rec(db, *design);
  sim::Kernel kernel(*design);
  rec.CaptureInitial(kernel.State());
  kernel.SetPhaseHook(&rec);
  auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().message;

  const auto vout_id = db.FindSignal("top.vout");
  ASSERT_TRUE(vout_id.has_value());
  EXPECT_TRUE(db.Signals()[vout_id->Index()].is_real);

  const auto tmp_dir = std::filesystem::temp_directory_path();
  const auto vcd_path = tmp_dir / "svpp_rnm_real_test.vcd";
  const auto fst_path = tmp_dir / "svpp_rnm_real_test.fst";

  ASSERT_TRUE(db.WriteVcd(vcd_path).has_value());
  auto loaded_vcd = wavedb::WaveDb::LoadVcd(vcd_path);
  ASSERT_TRUE(loaded_vcd.has_value()) << loaded_vcd.error().message;
  const auto vcd_sig = loaded_vcd->FindSignal("top.vout");
  ASSERT_TRUE(vcd_sig.has_value());
  EXPECT_TRUE(loaded_vcd->Signals()[vcd_sig->Index()].is_real);
  const auto tv_vcd = loaded_vcd->ValueAt(*vcd_sig, 25);
  ASSERT_TRUE(tv_vcd.has_value());
  EXPECT_NEAR(std::bit_cast<double>(tv_vcd->value.Resize(64, false).ToU64().value_or(0)), 3.3,
              1e-9);

  ASSERT_TRUE(db.WriteFst(fst_path).has_value());
  auto loaded_fst = wavedb::WaveDb::LoadFst(fst_path);
  ASSERT_TRUE(loaded_fst.has_value()) << loaded_fst.error().message;
  const auto fst_sig = loaded_fst->FindSignal("top.vout");
  ASSERT_TRUE(fst_sig.has_value());
  EXPECT_TRUE(loaded_fst->Signals()[fst_sig->Index()].is_real);
  const auto tv_fst = loaded_fst->ValueAt(*fst_sig, 25);
  ASSERT_TRUE(tv_fst.has_value());
  EXPECT_NEAR(std::bit_cast<double>(tv_fst->value.Resize(64, false).ToU64().value_or(0)), 3.3,
              1e-12);

  std::error_code ec;
  std::filesystem::remove(vcd_path, ec);
  std::filesystem::remove(fst_path, ec);
}

TEST(RnmAmsTest, LockstepScRealPortCosimAdapter) {
  const std::string src = R"sv(
module top;
  real vin;
  real vout;
  initial begin
    vin = 1.0;
    #10;
    vin = 2.5;
    #10;
    $display("COSIM vout=%.2f", vout);
    $finish;
  end
endmodule
)sv";

  auto design = frontend::CompileString("rnm_cosim.sv", src);
  ASSERT_TRUE(design.has_value()) << design.error().message;

  class GainAdapter final : public sc::ScModelAdapter {
   public:
    void WritePort(std::string_view, const Logic4&) override {}
    void WriteRealPort(std::string_view port, double v) override {
      if (port == "vin")
        vin_ = v;
    }
    void AdvanceTo(uint64_t) override {}
    void SettleDeltas(uint64_t) override { vout_ = vin_ * 2.0; }
    std::optional<Logic4> ReadPort(std::string_view) const override { return std::nullopt; }
    std::optional<double> ReadRealPort(std::string_view port) const override {
      if (port == "vout")
        return vout_;
      return std::nullopt;
    }

   private:
    double vin_ = 0.0;
    double vout_ = 0.0;
  };

  GainAdapter adapter;
  std::vector<sc::PortBinding> bindings = {
      {.sv_path = "top.vin", .sc_port = "vin", .width = 64, .sv_to_sc = true, .is_real = true},
      {.sv_path = "top.vout",
       .sc_port = "vout",
       .width = 64,
       .sv_to_sc = false,
       .drive_sv = true,
       .is_real = true},
  };
  sc::CosimCoordinator coord(*design, adapter, std::move(bindings));
  auto rep = coord.Run();
  ASSERT_TRUE(rep.has_value()) << rep.error().message;
  const auto out_sig = rep->sc_wavedb.FindSignal("top.vout");
  ASSERT_TRUE(out_sig.has_value());
  EXPECT_TRUE(rep->sc_wavedb.Signals()[out_sig->Index()].is_real);
  const auto tv = rep->sc_wavedb.ValueAt(*out_sig, 20);
  ASSERT_TRUE(tv.has_value());
  EXPECT_NEAR(std::bit_cast<double>(tv->value.Resize(64, false).ToU64().value_or(0)), 5.0, 1e-12);
}

TEST(RnmAmsTest, AccelleraUvmMsPackageCompilesAndRuns) {
  const std::filesystem::path share_root = std::filesystem::path(SVPP_SOURCE_DIR) / "share";
  const std::filesystem::path uvm_dir = share_root / "uvm";
  const std::filesystem::path uvm_ms_dir = share_root / "uvm-ms";
  const std::filesystem::path vams_dir = share_root / "vams";
  ASSERT_TRUE(std::filesystem::exists(uvm_ms_dir / "uvm_ms_pkg.sv"));

  const std::string tb_src = R"sv(
`include "constants.vams"
module top;
  import uvm_pkg::*;
  import uvm_ms_pkg::*;

  class rc_proxy extends uvm_ms_proxy;
    real gain;
    function new(string name = "rc_proxy");
      super.new(name);
      gain = `M_PI;
    endfunction
  endclass

  rc_proxy p;
  initial begin
    p = new("my_rc");
    $display("UVM_MS name=%s gain=%.4f", p.name, p.gain);
    $finish;
  end
endmodule
)sv";

  const auto tb_path = std::filesystem::temp_directory_path() / "svpp_uvm_ms_tb.sv";
  {
    std::ofstream ofs(tb_path, std::ios::trunc);
    ofs << tb_src;
  }

  frontend::CompileOptions copts;
  copts.include_dirs = {uvm_dir, uvm_ms_dir, vams_dir};
  copts.features.enable_crv = true;
  copts.defines.emplace("UVM_HDL_NO_DPI", "1");
  copts.defines.emplace("UVM_REGEX_NO_DPI", "1");

  auto design = frontend::CompileFiles(
      {uvm_dir / "uvm_pkg.sv", uvm_ms_dir / "uvm_ms_pkg.sv", tb_path}, copts);
  std::error_code ec;
  std::filesystem::remove(tb_path, ec);

  ASSERT_TRUE(design.has_value()) << design.error().message;
  sim::Kernel kernel(*design);
  auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().message;
  EXPECT_NE(res->stdout_text.find("UVM_MS name=my_rc gain=3.1416"), std::string::npos)
      << "Stdout:\n"
      << res->stdout_text;
}

TEST(RnmAmsTest, SubUnitTimescalePrecisionDelayAndTimeFunctions) {
  const std::string src = R"sv(
`timescale 1ns/1ps
module top;
  real probe;
  initial begin
    probe = 0.0;
    #1.5;
    probe = 1.0;
    $display("T1 rt=%.3f t=%0d st=%0d pct=%0t", $realtime, $time, $stime, $realtime);
    #500ps;
    probe = 2.0;
    $display("T2 rt=%.3f t=%0d", $realtime, $time);
    #0.25ns;
    probe = 3.0;
    $display("T3 rt=%.3f t=%0d", $realtime, $time);
    #1step;
    probe = 4.0;
    $display("T4 rt=%.3f t=%0d", $realtime, $time);
    $finish;
  end
endmodule
)sv";

  auto design = frontend::CompileString("sub_unit_ts.sv", src);
  ASSERT_TRUE(design.has_value()) << design.error().message;
  EXPECT_EQ(design->timescale.TicksPerUnit(), 1000u);

  wavedb::WaveDb db;
  wavedb::WaveDbRecorder rec(db, *design);
  sim::Kernel kernel(*design);
  rec.CaptureInitial(kernel.State());
  kernel.SetPhaseHook(&rec);
  auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().message;

  EXPECT_EQ(res->end_time, 2251u);
  EXPECT_NE(res->stdout_text.find("T1 rt=1.500 t=2 st=2 pct=1.5"), std::string::npos)
      << "Stdout:\n"
      << res->stdout_text;
  EXPECT_NE(res->stdout_text.find("T2 rt=2.000 t=2"), std::string::npos) << "Stdout:\n"
                                                                         << res->stdout_text;
  EXPECT_NE(res->stdout_text.find("T3 rt=2.250 t=2"), std::string::npos) << "Stdout:\n"
                                                                         << res->stdout_text;
  EXPECT_NE(res->stdout_text.find("T4 rt=2.251 t=2"), std::string::npos) << "Stdout:\n"
                                                                         << res->stdout_text;

  const auto sig = db.FindSignal("top.probe");
  ASSERT_TRUE(sig.has_value());
  EXPECT_EQ(db.TimescaleExp(), -12);
  EXPECT_EQ(db.TimeunitExp(), -9);
  auto read_real_at = [&](uint64_t t_ps) -> double {
    const auto tv = db.ValueAt(*sig, t_ps);
    if (!tv.has_value()) {
      return -1.0;
    }
    return std::bit_cast<double>(tv->value.Resize(64, false).ToU64().value_or(0));
  };
  EXPECT_NEAR(read_real_at(1499), 0.0, 1e-12);
  EXPECT_NEAR(read_real_at(1500), 1.0, 1e-12);
  EXPECT_NEAR(read_real_at(2000), 2.0, 1e-12);
  EXPECT_NEAR(read_real_at(2250), 3.0, 1e-12);
  EXPECT_NEAR(read_real_at(2251), 4.0, 1e-12);
}

}  // namespace
