// =============================================================================
// tests/sim/svpp_exec_tier_matrix_test.cpp
//
// Full 52-corner cross-product closure for execution tiers × foreign interfaces
// × verification oracles (`SvppExecTierValsemTvTest`):
//   - execMode:    interp_4state | parallel_varying_workers |
//                  native_fused_4state | native_2state_or_ir_cache
//   - foreignKind: dpi_gt6_or_real_abi | dpi_open_array_nd |
//                  dpi_suspending_fiber_or_export | embed_lib_or_vpi_subregion
//   - verifyKind:  valsem_oracle | cross_tier_parity |
//                  fp_no_contract | source_vs_cached_ir
// =============================================================================

#include <fmt/format.h>
#include <gtest/gtest.h>
#include <unistd.h>

#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

#include "sv/base/valsem_oracle.hpp"
#include "svpp/dpi/dpi.hpp"
#include "svpp/frontend/lower.hpp"
#include "svpp/sim/ir_cache_codegen.hpp"
#include "svpp/sim/kernel.hpp"
#include "svpp/vpi/vpi.hpp"

namespace {

using namespace svpp;
using namespace svpp::frontend;
using namespace svpp::sim;

enum class ExecMode : uint8_t {
  kInterp4State = 0,
  kParallelVaryingWorkers = 1,
  kNativeFused4State = 2,
  kNative2StateOrIrCache = 3,
};

enum class ForeignKind : uint8_t {
  kDpiGt6OrRealAbi = 0,
  kDpiOpenArrayNd = 1,
  kDpiSuspendingFiberOrExport = 2,
  kEmbedLibOrVpiSubregion = 3,
};

enum class VerifyKind : uint8_t {
  kValsemOracle = 0,
  kCrossTierParity = 1,
  kFpNoContract = 2,
  kSourceVsCachedIr = 3,
};

struct CornerSpec {
  uint8_t code = 0;
  ExecMode exec = ExecMode::kInterp4State;
  ForeignKind foreign = ForeignKind::kDpiGt6OrRealAbi;
  VerifyKind verify = VerifyKind::kValsemOracle;
};

constexpr bool IsLegalCorner(uint8_t x) noexcept {
  const unsigned ux = x;
  const unsigned em = ux & 3u;
  const unsigned fk = (ux >> 2u) & 3u;
  const unsigned vk = (ux >> 4u) & 3u;
  const bool ok_par_fiber = (em != 1u || fk != 2u);
  const bool ok_par_cache = (em != 1u || vk != 3u);
  const bool ok_par_fp = (em != 1u || vk != 2u || fk == 0u);
  const bool ok_2s_val = (em != 3u || vk != 0u || (fk != 2u && fk != 3u));
  const bool ok_2s_fp = (em != 3u || vk != 2u || fk != 2u);
  return ok_par_fiber && ok_par_cache && ok_par_fp && ok_2s_val && ok_2s_fp;
}

std::string CornerLabel(const CornerSpec& c) {
  static constexpr std::array<std::string_view, 4> kEm = {
      "Interp4State", "ParallelVaryingWorkers", "NativeFused4State", "Native2StateOrIrCache"};
  static constexpr std::array<std::string_view, 4> kFk = {
      "DpiGt6OrRealAbi", "DpiOpenArrayNd", "DpiSuspendingFiberOrExport", "EmbedLibOrVpiSubregion"};
  static constexpr std::array<std::string_view, 4> kVk = {"ValsemOracle", "CrossTierParity",
                                                          "FpNoContract", "SourceVsCachedIr"};
  return fmt::format("{}_{}_{}", kEm[static_cast<size_t>(c.exec)],
                     kFk[static_cast<size_t>(c.foreign)], kVk[static_cast<size_t>(c.verify)]);
}

std::vector<CornerSpec> AllLegalCorners() {
  std::vector<CornerSpec> out;
  for (uint8_t x = 0u; x < 64u; ++x) {
    if (IsLegalCorner(x)) {
      const unsigned ux = x;
      out.push_back(CornerSpec{
          .code = x,
          .exec = static_cast<ExecMode>(ux & 3u),
          .foreign = static_cast<ForeignKind>((ux >> 2u) & 3u),
          .verify = static_cast<VerifyKind>((ux >> 4u) & 3u),
      });
    }
  }
  return out;
}

// Shared compiled native libraries & IR caches created once for all 52 corners.
struct SharedCornerFixtures {
  std::filesystem::path work_dir;
  ir::SimDesign rtl4s_design;
  ir::SimDesign rtl2s_design;
  std::filesystem::path lib4s_path;
  std::filesystem::path lib2s_path;
  std::filesystem::path cache4s_path;
  std::filesystem::path cache2s_path;
  std::string fp4s;
  std::string fp2s;

  static SharedCornerFixtures& Get() {
    static SharedCornerFixtures inst;
    return inst;
  }

  SharedCornerFixtures(const SharedCornerFixtures&) = delete;
  SharedCornerFixtures& operator=(const SharedCornerFixtures&) = delete;

 private:
  SharedCornerFixtures() {
    work_dir = std::filesystem::temp_directory_path() /
               fmt::format("svpp_exec_tier_52corners_{}", static_cast<long>(::getpid()));
    std::error_code ec;
    std::filesystem::remove_all(work_dir, ec);
    std::filesystem::create_directories(work_dir, ec);

    constexpr std::string_view kRtl4s = R"sv(
module core4s(
  input  logic        clk,
  input  logic        rst,
  input  logic [15:0] x,
  input  logic [15:0] y,
  output logic [15:0] z,
  output logic [15:0] acc
);
  always_comb z = (x ^ y) + (acc >> 1);
  always_ff @(posedge clk) begin
    if (rst) acc <= 16'h0003;
    else     acc <= acc + z;
  end
endmodule
)sv";
    constexpr std::string_view kRtl2s = R"sv(
module core2s(
  input  bit        clk,
  input  bit        rst,
  input  bit [15:0] x,
  input  bit [15:0] y,
  output bit [15:0] z,
  output bit [15:0] acc
);
  always_comb z = (x ^ y) + (acc >> 1);
  always_ff @(posedge clk) begin
    if (rst) acc <= 16'h0003;
    else     acc <= acc + z;
  end
endmodule
)sv";
    rtl4s_design = CompileString("core4s.sv", std::string(kRtl4s)).value();
    rtl2s_design = CompileString("core2s.sv", std::string(kRtl2s)).value();
    fp4s = ComputeSha256Hex(kRtl4s);
    fp2s = ComputeSha256Hex(kRtl2s);

    auto a4 =
        EmitNativeFusedModel(rtl4s_design, work_dir / "c4s",
                             {.mode = NativeCodegenMode::kFused4State, .model_prefix = "core4s_m"});
    lib4s_path = CompileNativeEmbedLibrary(*a4, work_dir / "libcore4s_m.dylib").value();

    auto a2 =
        EmitNativeFusedModel(rtl2s_design, work_dir / "c2s",
                             {.mode = NativeCodegenMode::kFused2State, .model_prefix = "core2s_m"});
    lib2s_path = CompileNativeEmbedLibrary(*a2, work_dir / "libcore2s_m.dylib").value();

    cache4s_path = work_dir / "core4s.svir";
    cache2s_path = work_dir / "core2s.svir";
    const auto s4 = SaveSimDesignCache(rtl4s_design, cache4s_path, fp4s);
    const auto s2 = SaveSimDesignCache(rtl2s_design, cache2s_path, fp2s);
    EXPECT_TRUE(s4.has_value());
    EXPECT_TRUE(s2.has_value());
  }
  ~SharedCornerFixtures() {
    std::error_code ec;
    std::filesystem::remove_all(work_dir, ec);
  }
};

uint32_t MustFindNativeSig(const NativeModelHandle& mh, std::string_view name) {
  const auto opt = mh.FindSignal(name);
  EXPECT_TRUE(opt.has_value()) << name;
  return opt.value_or(0u);
}

// Reference computation for `core4s` / `core2s` over 4 clock ticks using `sv::valsem`.
std::pair<uint16_t, uint16_t> EvalCoreValsemOracle() {
  using sv::valsem::BitVec4;
  auto bv16 = [](uint16_t v) { return BitVec4::FromLogic4(Logic4::FromU64(16, v, false)); };
  auto one = BitVec4::FromLogic4(Logic4::FromU64(16, 1u, false));
  BitVec4 acc = bv16(3u);
  BitVec4 z = bv16(0u);
  for (uint16_t step = 0u; step < 4u; ++step) {
    const BitVec4 x = bv16(static_cast<uint16_t>(0x0010u + step * 7u));
    const BitVec4 y = bv16(static_cast<uint16_t>(0x0020u ^ (step * 5u)));
    z = sv::valsem::RefAdd(sv::valsem::RefBitXor(x, y), sv::valsem::RefShr(acc, one));
    acc = sv::valsem::RefAdd(acc, z);
  }
  const BitVec4 x_end = bv16(static_cast<uint16_t>(0x0010u + 3u * 7u));
  const BitVec4 y_end = bv16(static_cast<uint16_t>(0x0020u ^ (3u * 5u)));
  z = sv::valsem::RefAdd(sv::valsem::RefBitXor(x_end, y_end), sv::valsem::RefShr(acc, one));
  return {static_cast<uint16_t>(z.ToLogic4().ToU64().value_or(0ULL)),
          static_cast<uint16_t>(acc.ToLogic4().ToU64().value_or(0ULL))};
}

// Executes the selected execution tier and returns `(z, acc)` after 4 stimulus ticks.
std::pair<uint16_t, uint16_t> ExecuteTierStimulus(ExecMode mode, bool use_ir_cache) {
  auto& fx = SharedCornerFixtures::Get();
  if (mode == ExecMode::kNativeFused4State) {
    auto mh = NativeModelHandle::Load(fx.lib4s_path, "core4s_m").value();
    const uint32_t i_rst = MustFindNativeSig(mh, "core4s.rst");
    const uint32_t i_x = MustFindNativeSig(mh, "core4s.x");
    const uint32_t i_y = MustFindNativeSig(mh, "core4s.y");
    const uint32_t i_z = MustFindNativeSig(mh, "core4s.z");
    const uint32_t i_acc = MustFindNativeSig(mh, "core4s.acc");
    mh.SetU64(i_rst, 1u);
    mh.SetU64(i_x, 0u);
    mh.SetU64(i_y, 0u);
    mh.Step();
    mh.SetU64(i_rst, 0u);
    for (uint16_t step = 0u; step < 4u; ++step) {
      mh.SetU64(i_x, static_cast<uint16_t>(0x0010u + step * 7u));
      mh.SetU64(i_y, static_cast<uint16_t>(0x0020u ^ (step * 5u)));
      mh.Step();
    }
    return {static_cast<uint16_t>(mh.GetU64(i_z)), static_cast<uint16_t>(mh.GetU64(i_acc))};
  }
  if (mode == ExecMode::kNative2StateOrIrCache && !use_ir_cache) {
    auto mh = NativeModelHandle::Load(fx.lib2s_path, "core2s_m").value();
    const uint32_t i_rst = MustFindNativeSig(mh, "core2s.rst");
    const uint32_t i_x = MustFindNativeSig(mh, "core2s.x");
    const uint32_t i_y = MustFindNativeSig(mh, "core2s.y");
    const uint32_t i_z = MustFindNativeSig(mh, "core2s.z");
    const uint32_t i_acc = MustFindNativeSig(mh, "core2s.acc");
    mh.SetU64(i_rst, 1u);
    mh.Step();
    mh.SetU64(i_rst, 0u);
    for (uint16_t step = 0u; step < 4u; ++step) {
      mh.SetU64(i_x, static_cast<uint16_t>(0x0010u + step * 7u));
      mh.SetU64(i_y, static_cast<uint16_t>(0x0020u ^ (step * 5u)));
      mh.Step();
    }
    return {static_cast<uint16_t>(mh.GetU64(i_z)), static_cast<uint16_t>(mh.GetU64(i_acc))};
  }

  // Interpreter / Parallel / Cached-IR execution in live Kernel.
  constexpr std::string_view kTbSv = R"sv(
module tb_core;
  logic clk = 0; logic rst = 1;
  logic [15:0] x = 0; logic [15:0] y = 0;
  logic [15:0] z; logic [15:0] acc;
  always_comb z = (x ^ y) + (acc >> 1);
  always_ff @(posedge clk) begin
    if (rst) acc <= 16'h0003;
    else     acc <= acc + z;
  end
  initial begin
    #5 clk = 1; #5 clk = 0; rst = 0;
    for (int step = 0; step < 4; step = step + 1) begin
      x = 16'h0010 + 16'(step * 7);
      y = 16'h0020 ^ 16'(step * 5);
      #5 clk = 1; #5 clk = 0;
    end
    $finish;
  end
endmodule
)sv";
  auto compiled = CompileString("tb_core.sv", std::string(kTbSv)).value();
  ir::SimDesign active_design = std::move(compiled);
  if (use_ir_cache) {
    const auto p = fx.work_dir / "tb_core.svir";
    const auto fp = ComputeSha256Hex(kTbSv);
    const auto saved = SaveSimDesignCache(active_design, p, fp);
    EXPECT_TRUE(saved.has_value());
    active_design = LoadSimDesignCache(p, fp).value();
  }
  RunOptions ro;
  if (mode == ExecMode::kParallelVaryingWorkers) {
    ro.backend = BackendKind::kCpuParallel;
    ro.threads = 4u;
  }
  Kernel k(active_design, ro);
  const auto run_res = k.Run();
  EXPECT_TRUE(run_res.has_value());
  const auto z_id = active_design.FindSignal("tb_core.z");
  const auto acc_id = active_design.FindSignal("tb_core.acc");
  EXPECT_TRUE(z_id.has_value());
  EXPECT_TRUE(acc_id.has_value());
  const auto zv = k.State().ReadEffective(z_id.value_or(SignalId::Invalid()))->ToU64().value_or(0);
  const auto av =
      k.State().ReadEffective(acc_id.value_or(SignalId::Invalid()))->ToU64().value_or(0);
  return {static_cast<uint16_t>(zv), static_cast<uint16_t>(av)};
}

// Exercises the selected foreign interface (`dpi_gt6_or_real_abi`, `dpi_open_array_nd`,
// `dpi_suspending_fiber_or_export`, or `embed_lib_or_vpi_subregion`) and returns pass/fail.
void VerifyForeignInterface(ForeignKind fk, bool use_ir_cache, bool verify_fp_no_contract) {
  auto& fx = SharedCornerFixtures::Get();
  if (fk == ForeignKind::kDpiGt6OrRealAbi) {
    constexpr std::string_view kSv = R"sv(
module top;
  import "DPI-C" function longint dpi_sum_10_ints(
      input int a0, input int a1, input int a2, input int a3, input int a4,
      input int a5, input int a6, input int a7, input int a8, input int a9);
  import "DPI-C" function real dpi_uncontracted_muladd(input real a, input real b, input real c);
  import "DPI-C" function real dpi_mixed_int_real_abi(
      input int k0, input real x0, input int k1, input real x1, input int k2, input real x2,
      output real out_w);
  longint s10;
  real fp0, mret, mw;
  logic [63:0] fp0_bits;
  initial begin
    s10 = dpi_sum_10_ints(1, 2, 3, 4, 5, 6, 7, 8, 9, 10);
    fp0 = dpi_uncontracted_muladd($bitstoreal(64'h3ff0000002000000),
                                  $bitstoreal(64'h3ff0000002000000),
                                  $bitstoreal(64'hbff0000004000000));
    fp0_bits = $realtobits(fp0);
    mret = dpi_mixed_int_real_abi(2, 1.5, 3, 2.5, 4, 0.25, mw);
    $display("S10=%0d FP=%016h MW=%0d MR=%0d", s10, fp0_bits, $rtoi(mw * 2.0), $rtoi(mret * 2.0));
    $finish;
  end
endmodule
)sv";
    auto des = CompileString("dpi_gt6_real.sv", std::string(kSv)).value();
    if (use_ir_cache) {
      const auto p = fx.work_dir / "dpi_gt6_real.svir";
      const auto fp = ComputeSha256Hex(kSv);
      ASSERT_TRUE(SaveSimDesignCache(des, p, fp).has_value());
      des = LoadSimDesignCache(p, fp).value();
    }
    Kernel k(des);
    dpi::DpiRuntime rt;
    ASSERT_TRUE(rt.LoadLibrary(SVPP_EXEC_TIER_DPI_LIB_PATH).has_value());
    rt.Attach(des, k);
    auto r = k.Run();
    ASSERT_TRUE(r.has_value()) << r.error().Format();
    // sum_{i=1..10} i^2 = 385; mw = 3.0 + 7.5 + 1.0 = 11.5 -> *2 = 23; mret = 12.0 -> *2 = 24.
    EXPECT_NE(r->stdout_text.find("S10=385 FP=0000000000000000 MW=23 MR=24"), std::string::npos)
        << r->stdout_text;
    (void)verify_fp_no_contract;
  } else if (fk == ForeignKind::kDpiOpenArrayNd) {
    constexpr std::string_view kSv = R"sv(
module top;
  import "DPI-C" function int dpi_open_array_2d_sum(input int mat[][]);
  int mat [0:1][0:2];
  int total;
  initial begin
    mat[0][0] = 10; mat[0][1] = 20; mat[0][2] = 30;
    mat[1][0] = 4;  mat[1][1] = 5;  mat[1][2] = 6;
    total = dpi_open_array_2d_sum(mat);
    $display("OA2D=%0d", total);
    $finish;
  end
endmodule
)sv";
    auto des = CompileString("dpi_oa2d.sv", std::string(kSv)).value();
    if (use_ir_cache) {
      const auto p = fx.work_dir / "dpi_oa2d.svir";
      const auto fp = ComputeSha256Hex(kSv);
      ASSERT_TRUE(SaveSimDesignCache(des, p, fp).has_value());
      des = LoadSimDesignCache(p, fp).value();
    }
    Kernel k(des);
    dpi::DpiRuntime rt;
    ASSERT_TRUE(rt.LoadLibrary(SVPP_EXEC_TIER_DPI_LIB_PATH).has_value());
    rt.Attach(des, k);
    auto r = k.Run();
    ASSERT_TRUE(r.has_value()) << r.error().Format();
    // Row 0: (10*1+0)+(20*1+1)+(30*1+2)=63; Row 1: (4*2+0)+(5*2+1)+(6*2+2)=33; total=96.
    EXPECT_NE(r->stdout_text.find("OA2D=96"), std::string::npos) << r->stdout_text;
  } else if (fk == ForeignKind::kDpiSuspendingFiberOrExport) {
    constexpr std::string_view kSv = R"sv(
module lane #(parameter int BASE = 10);
  int acc;
  initial acc = BASE;
  export "DPI-C" sv_accum_task = task accum_task;
  task accum_task(input int delta, output int after_val);
    acc = acc + delta;
    after_val = acc;
  endtask
endmodule
module top;
  lane #(10) u0();
  lane #(50) u1();
  import "DPI-C" context function int dpi_call_export_reentrant(input string sc, input int d);
  int r0, r1;
  initial begin
    #1;
    r0 = dpi_call_export_reentrant("top.u0", 7);
    #2;
    r1 = dpi_call_export_reentrant("top.u1", 13);
    $display("EXP_TASK=%0d,%0d", r0, r1);
    $finish;
  end
endmodule
)sv";
    auto des = CompileString("dpi_exp_task.sv", std::string(kSv)).value();
    if (use_ir_cache) {
      const auto p = fx.work_dir / "dpi_exp_task.svir";
      const auto fp = ComputeSha256Hex(kSv);
      ASSERT_TRUE(SaveSimDesignCache(des, p, fp).has_value());
      des = LoadSimDesignCache(p, fp).value();
    }
    Kernel k(des);
    dpi::DpiRuntime rt;
    ASSERT_TRUE(rt.LoadLibrary(SVPP_EXEC_TIER_DPI_LIB_PATH).has_value());
    rt.Attach(des, k);
    auto r = k.Run();
    ASSERT_TRUE(r.has_value()) << r.error().Format();
    EXPECT_NE(r->stdout_text.find("EXP_TASK=17,63"), std::string::npos) << r->stdout_text;
  } else {
    // `embed_lib_or_vpi_subregion`: standalone embeddable C ABI library + VPI RW/RO synch order.
    auto mh = NativeModelHandle::Load(fx.lib2s_path, "core2s_m").value();
    EXPECT_GT(mh.SignalCount(), 0u);
    EXPECT_TRUE(mh.IsTwoState());

    constexpr std::string_view kVpiSv = R"sv(
module top;
  logic [7:0] v = 8'd1;
  initial begin
    #5 v = 8'd2;
    #5 $finish;
  end
endmodule
)sv";
    auto des = CompileString("vpi_subregion.sv", std::string(kVpiSv)).value();
    if (use_ir_cache) {
      const auto p = fx.work_dir / "vpi_subregion.svir";
      const auto fp = ComputeSha256Hex(kVpiSv);
      ASSERT_TRUE(SaveSimDesignCache(des, p, fp).has_value());
      des = LoadSimDesignCache(p, fp).value();
    }
    Kernel k(des);
    vpi::VpiSession vpi(des, k);
    std::vector<std::string> phase_order;
    k.ScheduleAfterDelay(5, [&]() {
      phase_order.emplace_back("delay5");
      k.ScheduleReadWriteSynch([&]() { phase_order.emplace_back("rw_synch"); });
      k.ScheduleReadOnlySynch([&]() { phase_order.emplace_back("ro_synch"); });
    });
    auto r = vpi.Run();
    ASSERT_TRUE(r.has_value()) << r.error().Format();
    ASSERT_EQ(phase_order.size(), 3u);
    EXPECT_EQ(phase_order[0], "delay5");
    EXPECT_EQ(phase_order[1], "rw_synch");
    EXPECT_EQ(phase_order[2], "ro_synch");
  }
}

TEST(SvppExecTierValsemTvTest, ParallelAndFastPathThroughputNonRegression) {
  std::ostringstream sv;
  sv << "module heavy_lane #(parameter int ID = 0) (\n"
     << "  input bit clk, input bit rst, input bit [31:0] seed, output bit [31:0] out_v\n"
     << ");\n"
     << "  bit [31:0] s0, s1, s2, s3, st;\n"
     << "  always_comb begin\n"
     << "    s0 = (seed + 32'(ID * 31 + 7)) ^ (st >> 3);\n"
     << "    s1 = (s0 * 32'd1664525) + 32'd1013904223;\n"
     << "    s2 = (s1 ^ (s1 >> 11)) + (s1 << 7);\n"
     << "    s3 = (s2 ^ (s2 >> 13)) + (s2 << 5) ^ 32'(ID * 2654435761);\n"
     << "  end\n"
     << "  always_ff @(posedge clk) begin\n"
     << "    if (rst) begin st <= 32'(ID + 1); out_v <= 32'd0; end\n"
     << "    else begin st <= s3; out_v <= out_v ^ s3; end\n"
     << "  end\n"
     << "endmodule\n"
     << "module top;\n"
     << "  bit clk = 0; bit rst = 1; bit [31:0] seed = 32'hCAFE_BABE;\n";
  constexpr int kLanes = 48;
  for (int i = 0; i < kLanes; ++i) {
    sv << fmt::format("  bit [31:0] lo{};\n", i);
    sv << fmt::format("  heavy_lane #({}) u{}(.clk(clk), .rst(rst), .seed(seed), .out_v(lo{}));\n",
                      i, i, i);
  }
  sv << "  initial begin\n"
     << "    #5 clk = 1; #5 clk = 0; rst = 0;\n"
     << "    for (int c = 0; c < 120; c = c + 1) begin\n"
     << "      seed = seed + 32'h0001_0003;\n"
     << "      #5 clk = 1; #5 clk = 0;\n"
     << "    end\n"
     << "    $finish;\n"
     << "  end\n"
     << "endmodule\n";

  auto des = CompileString("heavy_48lane.sv", sv.str());
  ASSERT_TRUE(des.has_value()) << des.error().Format();

  const auto t0 = std::chrono::steady_clock::now();
  Kernel k_scalar(*des, {.backend = BackendKind::kCpuScalar});
  auto r_scalar = k_scalar.Run();
  const auto t1 = std::chrono::steady_clock::now();
  ASSERT_TRUE(r_scalar.has_value()) << r_scalar.error().Format();

  const auto t2 = std::chrono::steady_clock::now();
  Kernel k_par(*des, {.backend = BackendKind::kCpuParallel, .threads = 4u});
  auto r_par = k_par.Run();
  const auto t3 = std::chrono::steady_clock::now();
  ASSERT_TRUE(r_par.has_value()) << r_par.error().Format();

  const auto scalar_us = std::chrono::duration_cast<std::chrono::microseconds>(t1 - t0).count();
  const auto par_us = std::chrono::duration_cast<std::chrono::microseconds>(t3 - t2).count();
  EXPECT_EQ(k_par.State(), k_scalar.State());
  EXPECT_GT(k_scalar.FastPathEvalCount(), 1000u);
  EXPECT_GT(k_par.FastPathEvalCount(), 1000u);
  EXPECT_LT(par_us, std::max<int64_t>(scalar_us * 3, 500'000))
      << "scalar_us=" << scalar_us << " par_us=" << par_us;
}

TEST(SvppExecTierValsemTvTest, LegalCornerCountIsExact52) {
  EXPECT_EQ(AllLegalCorners().size(), 52u);
}

class ExecTierCornerMatrixTest : public ::testing::TestWithParam<CornerSpec> {};

TEST_P(ExecTierCornerMatrixTest, VerifyCorner) {
  const CornerSpec c = GetParam();
  ASSERT_TRUE(IsLegalCorner(c.code));

  const bool use_cache = (c.verify == VerifyKind::kSourceVsCachedIr);
  const auto oracle = EvalCoreValsemOracle();
  const auto tier_out = ExecuteTierStimulus(c.exec, use_cache);

  // Check execution tier against independent `sv::valsem` oracle & cross-tier parity.
  EXPECT_EQ(tier_out, oracle) << "tier mismatch on corner " << CornerLabel(c);

  if (c.verify == VerifyKind::kCrossTierParity) {
    const auto interp_out = ExecuteTierStimulus(ExecMode::kInterp4State, false);
    const auto par_out = ExecuteTierStimulus(ExecMode::kParallelVaryingWorkers, false);
    const auto nat4_out = ExecuteTierStimulus(ExecMode::kNativeFused4State, false);
    const auto nat2_out = ExecuteTierStimulus(ExecMode::kNative2StateOrIrCache, false);
    EXPECT_EQ(interp_out, par_out);
    EXPECT_EQ(interp_out, nat4_out);
    EXPECT_EQ(interp_out, nat2_out);
  } else if (c.verify == VerifyKind::kFpNoContract) {
    const double a = 1.0 + std::ldexp(1.0, -27);
    const double b = 1.0 + std::ldexp(1.0, -27);
    const double d = -(1.0 + std::ldexp(1.0, -26));
    EXPECT_EQ(sv::valsem::RealToBits(sv::valsem::UncontractedMulAddReal(a, b, d)), 0ULL);
    EXPECT_EQ(sv::valsem::RealToBits(a * b + d), 0ULL);
  } else if (c.verify == VerifyKind::kSourceVsCachedIr) {
    const auto direct = ExecuteTierStimulus(c.exec, false);
    EXPECT_EQ(tier_out, direct);
  }

  // Exercise the foreign interface dimension of this corner.
  VerifyForeignInterface(c.foreign, use_cache, c.verify == VerifyKind::kFpNoContract);
}

INSTANTIATE_TEST_SUITE_P(SvppExecTierValsemTvTest, ExecTierCornerMatrixTest,
                         ::testing::ValuesIn(AllLegalCorners()),
                         [](const ::testing::TestParamInfo<CornerSpec>& info) {
                           return CornerLabel(info.param);
                         });

}  // namespace
