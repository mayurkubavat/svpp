/// @file svpp_c5_test.cpp
/// @brief End-to-end GoogleTest suite for Milestone C5:
///   - `libs/svpp_sc`: planar `sc_lv` conversion, SV->SC XGuard, TLM-2.0 quantum keeper,
///                    lockstep RTL-vs-SC match & bug-divergence detection (`DiffTraces`)
///   - `libs/svpp_dpi`: real compiled-C shared library via `dlopen`, 4-state `svLogicVecVal`,
///                     `svGetScope`/`svSetScope`, and C->SV `export "DPI-C"`
///   - `libs/svpp_vpi`: real compiled-C VPI plugin (`vlog_startup_routines`), `cbValueChange`,
///                     and `cocotb 2.1.0` host discovery

#include <gtest/gtest.h>

#include <filesystem>
#include <string>
#include <string_view>
#include <unordered_map>

#include "svpp/dpi/dpi.hpp"
#include "svpp/frontend/lower.hpp"
#include "svpp/sc/cosim.hpp"
#include "svpp/sim/kernel.hpp"
#include "svpp/vpi/vpi.hpp"

namespace {

// Pure C++23 lockstep reference model matching
// `tests/fixtures/systemc/comb_alu/rtl/comb_alu_dut.sv`.
class CombAluScModel final : public svpp::sc::ScModelAdapter {
 public:
  void WritePort(std::string_view sc_port, const svpp::Logic4& value) override {
    inputs_[std::string(sc_port)] = static_cast<uint32_t>(value.ToU64().value_or(0));
  }

  void AdvanceTo(uint64_t target_time) override {
    (void)target_time;
    const uint32_t a = inputs_["a"];
    const uint32_t b = inputs_["b"];
    const uint32_t op = inputs_["op"];
    uint32_t y = 0;
    switch (op) {
      case 0:
        y = a + b;
        break;
      case 1:
        y = a - b;
        break;
      case 2:
        y = a & b;
        break;
      case 3:
        y = a | b;
        break;
      case 4:
        y = a ^ b;
        break;
      case 5:
        y = a << (b & 31u);
        break;
      case 6:
        y = a >> (b & 31u);
        break;
      default:
        y = 0;
        break;
    }
    y_ = svpp::Logic4::FromU64(32, y, false);
    zero_ = svpp::Logic4::FromU64(1, y == 0u ? 1u : 0u, false);
  }

  std::optional<svpp::Logic4> ReadPort(std::string_view sc_port) const override {
    if (sc_port == "y") {
      return y_;
    }
    if (sc_port == "zero") {
      return zero_;
    }
    return std::nullopt;
  }

 private:
  std::unordered_map<std::string, uint32_t> inputs_;
  svpp::Logic4 y_ = svpp::Logic4::Zero(32);
  svpp::Logic4 zero_ = svpp::Logic4::Zero(1);
};

TEST(SvppScTest, PlanarScLvRoundTripAndTlmQuantumKeeper) {
  const auto lit = svpp::Logic4::ParseSvLiteral("8'b10xz_01zx");
  ASSERT_TRUE(lit.has_value());
  const svpp::sc::ScLvWords lv = svpp::sc::Logic4ToScLv(*lit);
  const svpp::Logic4 back = svpp::sc::ScLvToLogic4(lv, false);
  EXPECT_EQ(*lit, back);

  svpp::sc::TlmQuantumKeeper qk(25);
  qk.Inc(10);
  EXPECT_FALSE(qk.NeedSync());
  qk.Inc(20);
  EXPECT_TRUE(qk.NeedSync());
  EXPECT_EQ(qk.Sync(), 30u);
  EXPECT_EQ(qk.SyncCount(), 1u);
  EXPECT_EQ(qk.LocalOffset(), 0u);
}

TEST(SvppScTest, LockstepCosimMatchBugDetectionAndXGuard) {
  constexpr std::string_view kTbClean = R"sv(
    module top;
      logic [31:0] a, b, y;
      logic [2:0]  op;
      logic        zero;

      always_comb begin
        case (op)
          3'd0: y = a + b;
          3'd4: y = a ^ b;
          default: y = 32'd0;
        endcase
        zero = (y == 32'd0);
      end

      initial begin
        a = 32'd15; b = 32'd27; op = 3'd0; #5;
        a = 32'h00FF; b = 32'h0F0F; op = 3'd4; #5;
        $finish;
      end
    endmodule
  )sv";

  constexpr std::string_view kTbBuggy = R"sv(
    module top;
      logic [31:0] a, b, y;
      logic [2:0]  op;
      logic        zero;

      always_comb begin
        case (op)
          3'd0: y = a + b;
          3'd4: y = a ^ b ^ 32'h1; // injected RTL bug!
          default: y = 32'd0;
        endcase
        zero = (y == 32'd0);
      end

      initial begin
        a = 32'd15; b = 32'd27; op = 3'd0; #5;
        a = 32'h00FF; b = 32'h0F0F; op = 3'd4; #5;
        $finish;
      end
    endmodule
  )sv";

  const std::vector<svpp::sc::PortBinding> bindings = {
      {.sv_path = "top.a", .sc_port = "a", .width = 32, .sv_to_sc = true, .sc_is_2state = true},
      {.sv_path = "top.b", .sc_port = "b", .width = 32, .sv_to_sc = true, .sc_is_2state = true},
      {.sv_path = "top.op", .sc_port = "op", .width = 3, .sv_to_sc = true, .sc_is_2state = true},
      {.sv_path = "top.y", .sc_port = "y", .width = 32, .sv_to_sc = false, .sc_is_2state = true},
      {.sv_path = "top.zero",
       .sc_port = "zero",
       .width = 1,
       .sv_to_sc = false,
       .sc_is_2state = true},
  };

  // 1. Clean RTL matches SystemC reference across all timestamps.
  auto clean_design = svpp::frontend::CompileString("alu_clean.sv", std::string(kTbClean));
  ASSERT_TRUE(clean_design.has_value());
  CombAluScModel sc_clean;
  svpp::sc::CosimCoordinator coord_clean(*clean_design, sc_clean, bindings);
  auto rep_clean = coord_clean.Run();
  ASSERT_TRUE(rep_clean.has_value()) << rep_clean.error().Format();
  EXPECT_TRUE(rep_clean->equivalent) << rep_clean->diff_packet.ToJson();
  EXPECT_TRUE(rep_clean->x_violations.empty());

  // 2. Buggy RTL diverges at exact timestamp t_div = 5!
  auto bug_design = svpp::frontend::CompileString("alu_bug.sv", std::string(kTbBuggy));
  ASSERT_TRUE(bug_design.has_value());
  CombAluScModel sc_bug;
  svpp::sc::CosimCoordinator coord_bug(*bug_design, sc_bug, bindings);
  auto rep_bug = coord_bug.Run();
  ASSERT_TRUE(rep_bug.has_value()) << rep_bug.error().Format();
  EXPECT_FALSE(rep_bug->equivalent);
  ASSERT_TRUE(rep_bug->diff_packet.first_divergence_time.has_value());
  EXPECT_EQ(*rep_bug->diff_packet.first_divergence_time, 5u);

  // 3. SV->SC XGuard catches 4-state X crossing into 2-state SC port!
  constexpr std::string_view kTbXLeak = R"sv(
    module top;
      logic [31:0] a, b, y;
      logic [2:0]  op;
      logic        zero;
      assign y = a;
      assign zero = (y == 32'd0);
      initial begin
        a = 32'h0; b = 32'h0; op = 3'd0; #5;
        a = 32'hxxxx_1234; #5;
        $finish;
      end
    endmodule
  )sv";
  auto x_design = svpp::frontend::CompileString("xleak.sv", std::string(kTbXLeak));
  ASSERT_TRUE(x_design.has_value());
  CombAluScModel sc_x;
  svpp::sc::CosimCoordinator coord_x(*x_design, sc_x, bindings,
                                     svpp::sc::XGuardMode::kWarnAndCoerceZero);
  auto rep_x = coord_x.Run();
  ASSERT_TRUE(rep_x.has_value());
  ASSERT_FALSE(rep_x->x_violations.empty());
  EXPECT_EQ(rep_x->x_violations[0].sv_signal, "top.a");
  EXPECT_EQ(rep_x->x_violations[0].time, 5u);
}

TEST(SvppDpiTest, DynamicLibraryFourStateMarshalingScopeAndExport) {
  auto lib = svpp::dpi::DpiLibrary::Open(SVPP_DPI_SAMPLE_LIB_PATH);
  ASSERT_TRUE(lib.has_value()) << lib.error().Format();

  // 1. 2-state C function call.
  using AddFn = int32_t (*)(int32_t, int32_t);
  auto add_fn = lib->Lookup<AddFn>("dpi_add_i32");
  ASSERT_TRUE(add_fn.has_value()) << add_fn.error().Format();
  EXPECT_EQ((*add_fn)(19, 23), 42);

  // 2. 4-state svLogicVecVal marshaling preserving X & Z across C boundary.
  using InvFn = void (*)(const svLogicVecVal*, svLogicVecVal*);
  auto inv_fn = lib->Lookup<InvFn>("dpi_invert_known_4state");
  ASSERT_TRUE(inv_fn.has_value()) << inv_fn.error().Format();
  const auto in_l4 = svpp::Logic4::ParseSvLiteral("8'b10xz_01zx");
  ASSERT_TRUE(in_l4.has_value());
  const auto in_vec = svpp::dpi::Logic4ToSvLogicVec(*in_l4);
  svLogicVecVal out_vec{0, 0};
  (*inv_fn)(in_vec.data(), &out_vec);
  const svpp::Logic4 out_l4 = svpp::dpi::SvLogicVecToLogic4(&out_vec, 8, false);
  const auto expected = svpp::Logic4::ParseSvLiteral("8'b01xz_10zx");
  ASSERT_TRUE(expected.has_value());
  EXPECT_EQ(out_l4, *expected);

  // 3. Context scope API (`svGetScope` / `svSetScope` / `svGetNameFromScope`).
  svpp::dpi::DpiScopeTable scopes;
  svScope sc = scopes.RegisterScope("top.u_alu");
  svSetScope(sc);
  using ScopeFn = int32_t (*)(const char*);
  auto scope_fn = lib->Lookup<ScopeFn>("dpi_check_scope");
  ASSERT_TRUE(scope_fn.has_value());
  EXPECT_EQ((*scope_fn)("top.u_alu"), 1);

  // 4. C->SV export trampoline registry.
  svpp::dpi::RegisterExportCallback("sv_double", [](int64_t x) { return x * 2; });
  auto exp_res = svpp::dpi::InvokeExportCallback("sv_double", 21);
  ASSERT_TRUE(exp_res.has_value());
  EXPECT_EQ(*exp_res, 42);
  svpp::dpi::ClearExportCallbacks();
}

TEST(SvppDpiTest, LiveSvImportAndExportExecutionInsideKernel) {
  constexpr std::string_view kSv = R"sv(
    module top;
      import "DPI-C" pure function int dpi_add_i32(input int a, input int b);
      import "DPI-C" function void dpi_invert_known_4state(input logic [7:0] a, output logic [7:0] b);
      import "DPI-C" context function int dpi_check_scope(input string expected);
      import "DPI-C" context function int dpi_call_sv_export(input int x);

      export "DPI-C" function sv_triple;
      function int sv_triple(input int v);
        return v * 3;
      endfunction

      int sum_r;
      logic [7:0] vec_in;
      logic [7:0] vec_out;
      int scope_ok;
      int cb_res;

      initial begin
        sum_r = dpi_add_i32(19, 23);
        vec_in = 8'b10xz_01zx;
        dpi_invert_known_4state(vec_in, vec_out);
        scope_ok = dpi_check_scope("top");
        cb_res = dpi_call_sv_export(13);
        $display("DPI sum=%0d vec=%b scope=%0d cb=%0d", sum_r, vec_out, scope_ok, cb_res);
        $finish;
      end
    endmodule
  )sv";

  auto design = svpp::frontend::CompileString("dpi_live.sv", std::string(kSv));
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  svpp::sim::Kernel kernel(*design);
  svpp::dpi::DpiRuntime dpi;
  ASSERT_TRUE(dpi.LoadLibrary(SVPP_DPI_SAMPLE_LIB_PATH).has_value());
  dpi.Attach(*design, kernel);

  auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_NE(res->stdout_text.find("DPI sum=42 vec=01xz10zx scope=1 cb=40"), std::string::npos)
      << res->stdout_text;
}

TEST(SvppVpiTest, CompiledCPluginCallbacksAndCocotbDiscovery) {
  constexpr std::string_view kSv = R"sv(
    module top;
      logic [7:0] cnt;
      initial begin
        cnt = 8'd0;
        #5; cnt = 8'd1;
        #5; cnt = 8'd2;
        #5; cnt = 8'd3;
        #5; $finish;
      end
    endmodule
  )sv";

  auto design = svpp::frontend::CompileString("vpi_cnt.sv", std::string(kSv));
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  svpp::sim::Kernel kernel(*design);
  svpp::vpi::VpiSession vpi(*design, kernel);
  ASSERT_TRUE(vpi.LoadPlugin(SVPP_VPI_SAMPLE_PLUGIN_PATH).has_value());

  auto res = vpi.Run();
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  const std::string& log = vpi.VpiLog();
  EXPECT_NE(log.find("VPI_START name=top.cnt size=8"), std::string::npos) << log;
  EXPECT_NE(log.find("VPI_CHG t=5"), std::string::npos) << log;
  EXPECT_NE(log.find("VPI_END changes=4 final=3"), std::string::npos) << log;

  // Verify `cocotb 2.1.0` discovery when installed on host.
  if (auto cocotb = svpp::vpi::DiscoverCocotbEnv(); cocotb.has_value()) {
    EXPECT_TRUE(std::filesystem::exists(cocotb->vpi_lib));
    EXPECT_FALSE(cocotb->pygpi_entry.empty());
  }
}

}  // namespace
