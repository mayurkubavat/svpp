// =============================================================================
// tests/sim/svpp_native_so_cache_test.cpp — Split Native C++20 Codegen +
// Content-Addressed `.o`/`.so` CAS Tests
// =============================================================================

#include <fmt/format.h>
#include <gtest/gtest.h>
#include <unistd.h>

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "svpp/cache/cas_store.hpp"
#include "svpp/dpi/native_so_cache.hpp"
#include "svpp/frontend/lower.hpp"
#include "svpp/sim/ir_cache_codegen.hpp"
#include "svpp/sim/kernel.hpp"

namespace {

using namespace svpp;
using namespace svpp::frontend;
using namespace svpp::sim;

struct ScopedTempDir {
  std::filesystem::path dir;
  explicit ScopedTempDir(std::string_view tag) {
    static std::atomic<uint64_t> seq{0u};
    const auto stamp =
        static_cast<uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count());
    dir = std::filesystem::temp_directory_path() /
          fmt::format("svpp_native_so_cache_{}_{}_{}_{}", tag, static_cast<long>(::getpid()), stamp,
                      seq.fetch_add(1u, std::memory_order_relaxed));
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
    std::filesystem::create_directories(dir, ec);
  }
  ~ScopedTempDir() {
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
  }
};

std::filesystem::path NativeLibPath(const std::filesystem::path& dir, std::string_view base) {
#ifdef __APPLE__
  return dir / fmt::format("lib{}.dylib", base);
#else
  return dir / fmt::format("lib{}.so", base);
#endif
}

uint64_t Mask64(uint32_t w) noexcept {
  return (w >= 64u) ? ~uint64_t{0} : ((w == 0u) ? 0ULL : ((uint64_t{1} << w) - 1ULL));
}

std::pair<uint64_t, uint64_t> Logic4ToAvalBval(const Logic4& v) noexcept {
  uint64_t val = 0ULL;
  uint64_t xz = 0ULL;
  const auto vw = v.ValWords();
  const auto xw = v.XzWords();
  if (!vw.empty()) {
    val |= static_cast<uint64_t>(vw[0]);
    xz |= static_cast<uint64_t>(xw[0]);
  }
  if (vw.size() > 1u) {
    val |= static_cast<uint64_t>(vw[1]) << 32u;
    xz |= static_cast<uint64_t>(xw[1]) << 32u;
  }
  const uint64_t m = Mask64(v.Width());
  return {(val ^ xz) & m, xz & m};
}

Logic4 AvalBvalToLogic4(uint32_t width, uint64_t aval, uint64_t bval) {
  const uint64_t m = Mask64(width);
  const uint64_t a = aval & m;
  const uint64_t b = bval & m;
  const uint64_t v = a ^ b;
  std::vector<uint32_t> vw{static_cast<uint32_t>(v & 0xFFFFFFFFULL)};
  std::vector<uint32_t> xw{static_cast<uint32_t>(b & 0xFFFFFFFFULL)};
  if (width > 32u) {
    vw.push_back(static_cast<uint32_t>(v >> 32u));
    xw.push_back(static_cast<uint32_t>(b >> 32u));
  }
  return Logic4::FromPlanes(width, false, std::move(vw), std::move(xw));
}

std::string MakeMultiTileSv(bool with_extra_wrapper_signals) {
  std::ostringstream oss;
  oss << R"sv(
module tile #(parameter int SALT = 16'h00A5) (
  input  logic        clk,
  input  logic        rst,
  input  logic [3:0]  sel,
  input  logic [15:0] in_a,
  input  logic [15:0] in_b,
  output wire  [15:0] out_net,
  output logic [15:0] out_q
);
  logic [15:0] acc_q;
  logic [7:0]  hi_q;
  logic [7:0]  lo_q;
  logic [15:0] comb_y;
  logic [7:0]  hi_comb;
  logic [7:0]  lo_comb;
  logic [15:0] direct_y;

  always_comb begin
    logic [15:0] tmp;
    logic [3:0]  nib;
    logic [15:0] mix;
    tmp = (in_a ^ in_b) + (acc_q & 16'h00FF) + 16'(SALT);
    nib = in_a[sel +: 4];
    mix = {2{nib, tmp[3:0]}};
    for (int k = 0; k < 4; k = k + 1) begin
      mix = mix ^ ({12'd0, tmp[k +: 4]} << k);
    end
    casez (sel)
      4'b1???: {hi_comb, lo_comb} = {tmp[7:0], tmp[15:8]} ^ mix;
      4'b01??: {hi_comb, lo_comb} = (tmp + mix) ^ 16'h5A3C;
      default: {hi_comb, lo_comb} = (tmp - mix) | {8'h00, hi_q ^ lo_q};
    endcase
    if (in_a[0]) begin
      comb_y = {hi_comb, lo_comb};
    end else begin
      comb_y = {lo_comb, hi_comb} ^ {hi_q, lo_q};
    end
  end

  assign direct_y = comb_y ^ 16'h1357;
  assign out_net  = direct_y + acc_q;
  assign out_q    = acc_q ^ {hi_q, lo_q};

  always_ff @(posedge clk) begin
    if (rst) begin
      acc_q <= 16'h0005;
      {hi_q, lo_q} <= 16'h1234;
    end else begin
      acc_q[7:0]   <= acc_q[7:0] + comb_y[7:0];
      acc_q[15:8]  <= acc_q[15:8] ^ direct_y[15:8];
      {hi_q, lo_q} <= direct_y + 16'h0011;
    end
  end
endmodule

module dut (
  input  logic        clk,
  input  logic        rst,
  input  logic [3:0]  sel,
  input  logic [15:0] in_a,
  input  logic [15:0] in_b,
  output logic [15:0] out_t0_net,
  output logic [15:0] out_t0_q,
  output logic [15:0] out_t3_net,
  output logic [15:0] out_t3_q
);
)sv";

  if (with_extra_wrapper_signals) {
    // Extra wrapper signals declared before tile instances shift all tile signal IDs!
    oss << "  logic [15:0] wrap_pad0;\n"
        << "  logic [15:0] wrap_pad1;\n"
        << "  logic [15:0] wrap_pad2;\n"
        << "  logic [15:0] wrap_xor;\n"
        << "  assign wrap_pad0 = in_a ^ 16'hA5A5;\n"
        << "  assign wrap_pad1 = in_b ^ 16'h5A5A;\n"
        << "  assign wrap_pad2 = wrap_pad0 + wrap_pad1;\n";
  }

  oss << R"sv(
  wire  [15:0] n0, n1, n2, n3;
  logic [15:0] q0, q1, q2, q3;

  tile #(.SALT(16'h00A5)) t0(.clk(clk), .rst(rst), .sel(sel), .in_a(in_a), .in_b(in_b), .out_net(n0), .out_q(q0));
  tile #(.SALT(16'h00A5)) t1(.clk(clk), .rst(rst), .sel(sel), .in_a(n0),   .in_b(q0),   .out_net(n1), .out_q(q1));
  tile #(.SALT(16'h00A5)) t2(.clk(clk), .rst(rst), .sel(sel), .in_a(n1),   .in_b(q1),   .out_net(n2), .out_q(q2));
  tile #(.SALT(16'h00A5)) t3(.clk(clk), .rst(rst), .sel(sel), .in_a(n2),   .in_b(q2),   .out_net(n3), .out_q(q3));

  assign out_t0_net = n0;
  assign out_t0_q   = q0;
  assign out_t3_net = n3;
  assign out_t3_q   = q3;
)sv";

  if (with_extra_wrapper_signals) {
    oss << "  assign wrap_xor = wrap_pad2 ^ n3 ^ q3;\n";
  }
  oss << "endmodule\n";
  return oss.str();
}

struct CycleStimulus {
  uint64_t rst_a = 0u;
  uint64_t sel_a = 0u;
  uint64_t sel_b = 0u;
  uint64_t in_a_a = 0u;
  uint64_t in_a_b = 0u;
  uint64_t in_b_a = 0u;
  uint64_t in_b_b = 0u;
};

std::vector<CycleStimulus> Make18CycleStimulus() {
  std::vector<CycleStimulus> stim;
  stim.reserve(18u);
  // Cycle 0: synchronous reset.
  stim.push_back(CycleStimulus{
      .rst_a = 1u, .sel_a = 2u, .in_a_a = 0x0123u, .in_b_a = 0x4567u});
  // Cycles 1..15: varied 2-state vectors exercising arithmetic, shifts, casez, slices.
  uint16_t a = 0x0123u;
  uint16_t b = 0x4567u;
  for (uint32_t cyc = 1u; cyc <= 15u; ++cyc) {
    a = static_cast<uint16_t>(a + 0x0317u * cyc);
    b = static_cast<uint16_t>((b ^ 0x1055u) + 0x0029u);
    stim.push_back(CycleStimulus{
        .rst_a = 0u,
        .sel_a = (cyc * 3u) & 0xFu,
        .in_a_a = a,
        .in_b_a = b,
    });
  }
  // Cycle 16: 4-state X/Z injection.
  stim.push_back(CycleStimulus{
      .rst_a = 0u,
      .sel_a = 0x6u,
      .sel_b = 0x2u,
      .in_a_a = 0xA53Du,
      .in_a_b = 0x0008u,
      .in_b_a = 0x005Au,
      .in_b_b = 0xF000u,
  });
  // Cycle 17: post-X/Z synchronous recovery.
  stim.push_back(CycleStimulus{
      .rst_a = 1u, .sel_a = 5u, .in_a_a = 0xCAFEu, .in_b_a = 0xBABEu});
  return stim;
}

using SignalTrace = std::vector<std::vector<std::pair<uint64_t, uint64_t>>>;

SignalTrace RunKernelReferenceTrace(const ir::SimDesign& design,
                                    const std::vector<CycleStimulus>& stim) {
  auto find_sig = [&](std::string_view path) -> SignalId {
    for (size_t i = 0u; i < design.signals.size(); ++i) {
      if (design.signals[i].full_path == path) {
        return SignalId(static_cast<uint32_t>(i));
      }
    }
    return SignalId::Invalid();
  };
  const SignalId s_clk = find_sig("dut.clk");
  const SignalId s_rst = find_sig("dut.rst");
  const SignalId s_sel = find_sig("dut.sel");
  const SignalId s_a = find_sig("dut.in_a");
  const SignalId s_b = find_sig("dut.in_b");
  EXPECT_TRUE(s_clk.IsValid());
  EXPECT_TRUE(s_rst.IsValid());
  EXPECT_TRUE(s_sel.IsValid());
  EXPECT_TRUE(s_a.IsValid());
  EXPECT_TRUE(s_b.IsValid());

  SignalTrace trace(stim.size());
  Kernel kernel(design, RunOptions{.backend = BackendKind::kCpuScalar,
                                   .max_time = static_cast<uint64_t>(stim.size() * 10u + 20u)});

  for (size_t c = 0u; c < stim.size(); ++c) {
    const uint64_t t_drive = static_cast<uint64_t>(c * 10u);
    const uint64_t t_pos = t_drive + 5u;
    const uint64_t t_fall = t_drive + 8u;
    const CycleStimulus st = stim[c];

    kernel.ScheduleAfterDelay(t_drive, [&, st]() {
      (void)kernel.ExternalDeposit(s_clk, AvalBvalToLogic4(1u, 0u, 0u));
      (void)kernel.ExternalDeposit(s_rst, AvalBvalToLogic4(1u, st.rst_a, 0u));
      (void)kernel.ExternalDeposit(s_sel, AvalBvalToLogic4(4u, st.sel_a, st.sel_b));
      (void)kernel.ExternalDeposit(s_a, AvalBvalToLogic4(16u, st.in_a_a, st.in_a_b));
      (void)kernel.ExternalDeposit(s_b, AvalBvalToLogic4(16u, st.in_b_a, st.in_b_b));
    });
    kernel.ScheduleAfterDelay(
        t_pos, [&]() { (void)kernel.ExternalDeposit(s_clk, AvalBvalToLogic4(1u, 1u, 0u)); });
    kernel.ScheduleAfterDelay(t_fall, [&, c]() {
      (void)kernel.ExternalDeposit(s_clk, AvalBvalToLogic4(1u, 0u, 0u));
      kernel.ScheduleReadOnlySynch([&, c]() {
        auto& row = trace[c];
        row.resize(design.signals.size());
        for (size_t i = 0u; i < design.signals.size(); ++i) {
          const auto val = kernel.State().ReadEffective(SignalId(static_cast<uint32_t>(i)));
          EXPECT_TRUE(val.has_value());
          if (val.has_value()) {
            row[i] = Logic4ToAvalBval(*val);
          }
        }
      });
    });
  }
  kernel.ScheduleAfterDelay(static_cast<uint64_t>(stim.size() * 10u + 2u),
                            [&]() { kernel.RequestFinish(); });

  const auto run_res = kernel.Run();
  EXPECT_TRUE(run_res.has_value()) << (run_res.has_value() ? "" : run_res.error().Format());
  return trace;
}

void VerifyNativeBitExactAgainstTrace(NativeModelHandle& mh, const ir::SimDesign& design,
                                      const std::vector<CycleStimulus>& stim,
                                      const SignalTrace& expected, std::string_view label) {
  ASSERT_EQ(mh.SignalCount(), static_cast<uint32_t>(design.signals.size())) << label;
  const auto i_clk = mh.FindSignal("dut.clk");
  const auto i_rst = mh.FindSignal("dut.rst");
  const auto i_sel = mh.FindSignal("dut.sel");
  const auto i_a = mh.FindSignal("dut.in_a");
  const auto i_b = mh.FindSignal("dut.in_b");
  ASSERT_TRUE(i_clk.has_value() && i_rst.has_value() && i_sel.has_value() && i_a.has_value() &&
              i_b.has_value())
      << label;

  mh.Set4State(*i_clk, 0u, 0u);
  for (size_t c = 0u; c < stim.size(); ++c) {
    const CycleStimulus& st = stim[c];
    mh.Set4State(*i_rst, st.rst_a, 0u);
    mh.Set4State(*i_sel, st.sel_a, st.sel_b);
    mh.Set4State(*i_a, st.in_a_a, st.in_a_b);
    mh.Set4State(*i_b, st.in_b_a, st.in_b_b);
    mh.Step();

    ASSERT_EQ(expected[c].size(), design.signals.size());
    for (uint32_t s = 0u; s < mh.SignalCount(); ++s) {
      const auto actual = mh.Get4State(s);
      ASSERT_EQ(actual, expected[c][s])
          << label << " cycle=" << c << " sig[" << s << "]=" << mh.SignalName(s);
    }
  }
}

std::vector<std::filesystem::path> FindCasEntries(const std::filesystem::path& root,
                                                  std::string_view ns) {
  std::vector<std::filesystem::path> files;
  const std::filesystem::path ns_dir = root / std::filesystem::path(ns);
  std::error_code ec;
  if (!std::filesystem::is_directory(ns_dir, ec) || ec) {
    return files;
  }
  for (const auto& entry : std::filesystem::recursive_directory_iterator(ns_dir, ec)) {
    if (entry.is_regular_file(ec) && entry.path().extension() == ".zst") {
      files.push_back(entry.path());
    }
  }
  return files;
}

TEST(SvppNativeSoCacheTest, ColdWarmIncrementalWrapperEditAndBitExactDifferential) {
  ScopedTempDir tmp("split_cas");
  const std::filesystem::path cas_dir = tmp.dir / "cas";
  const NativeCacheOptions cache_opts{.cache_dir = cas_dir, .disable_cache = false, .compile_jobs = 2u};
  const auto stim = Make18CycleStimulus();

  // 1. Cold build of 4-tile design.
  auto d_base = CompileString("tiles_v1.sv", MakeMultiTileSv(/*with_extra_wrapper_signals=*/false));
  ASSERT_TRUE(d_base.has_value()) << d_base.error().Format();
  ASSERT_GE(d_base->process_templates.size(), 4u);
  const SignalTrace trace_base = RunKernelReferenceTrace(*d_base, stim);

  const NativeCodegenOptions emit_opts{.mode = NativeCodegenMode::kFused4State,
                                       .model_prefix = "svpp_model"};
  auto split_v1 = EmitNativeSplitModel(*d_base, tmp.dir / "emit_v1", emit_opts);
  ASSERT_TRUE(split_v1.has_value()) << split_v1.error().Format();
  ASSERT_GE(split_v1->units.size(), 2u);
  EXPECT_TRUE(split_v1->units.back().is_driver);

  NativeCompileCacheStats cold_stats{};
  const std::filesystem::path lib_v1 = NativeLibPath(tmp.dir / "out", "tiles_v1");
  auto compiled_cold = CompileNativeSplitLibraryCached(*split_v1, lib_v1, cache_opts, &cold_stats);
  ASSERT_TRUE(compiled_cold.has_value()) << compiled_cold.error().Format();
  EXPECT_FALSE(cold_stats.linked_so_hit);
  EXPECT_EQ(cold_stats.obj_hits, 0u);
  EXPECT_GE(cold_stats.obj_misses, 2u);
  EXPECT_EQ(cold_stats.obj_misses, static_cast<uint32_t>(split_v1->units.size()));

  {
    auto mh_cold = NativeModelHandle::Load(*compiled_cold, emit_opts.model_prefix);
    ASSERT_TRUE(mh_cold.has_value()) << mh_cold.error().Format();
    VerifyNativeBitExactAgainstTrace(*mh_cold, *d_base, stim, trace_base, "cold");
  }

  // 2. Warm identical rebuild (re-emitted to a fresh dir, overwriting lib_v1 atomically).
  auto split_v1_warm = EmitNativeSplitModel(*d_base, tmp.dir / "emit_v1_warm", emit_opts);
  ASSERT_TRUE(split_v1_warm.has_value()) << split_v1_warm.error().Format();

  NativeCompileCacheStats warm_stats{};
  auto compiled_warm =
      CompileNativeSplitLibraryCached(*split_v1_warm, lib_v1, cache_opts, &warm_stats);
  ASSERT_TRUE(compiled_warm.has_value()) << compiled_warm.error().Format();
  EXPECT_TRUE(warm_stats.linked_so_hit);
  EXPECT_EQ(warm_stats.obj_misses, 0u);

  {
    auto mh_warm = NativeModelHandle::Load(*compiled_warm, emit_opts.model_prefix);
    ASSERT_TRUE(mh_warm.has_value()) << mh_warm.error().Format();
    VerifyNativeBitExactAgainstTrace(*mh_warm, *d_base, stim, trace_base, "warm");
  }

  // 3. Incremental wrapper/TB edit: extra signals shift tile signal IDs while `tile` is unchanged.
  auto d_edit = CompileString("tiles_v2.sv", MakeMultiTileSv(/*with_extra_wrapper_signals=*/true));
  ASSERT_TRUE(d_edit.has_value()) << d_edit.error().Format();
  ASSERT_GT(d_edit->signals.size(), d_base->signals.size());
  const SignalTrace trace_edit = RunKernelReferenceTrace(*d_edit, stim);

  auto split_v2 = EmitNativeSplitModel(*d_edit, tmp.dir / "emit_v2", emit_opts);
  ASSERT_TRUE(split_v2.has_value()) << split_v2.error().Format();

  NativeCompileCacheStats incr_stats{};
  const std::filesystem::path lib_v2 = NativeLibPath(tmp.dir / "out", "tiles_v2");
  auto compiled_incr = CompileNativeSplitLibraryCached(*split_v2, lib_v2, cache_opts, &incr_stats);
  ASSERT_TRUE(compiled_incr.has_value()) << compiled_incr.error().Format();
  EXPECT_FALSE(incr_stats.linked_so_hit);
  EXPECT_GE(incr_stats.obj_hits, 1u);
  EXPECT_EQ(incr_stats.obj_misses, 1u);
  EXPECT_EQ(incr_stats.obj_hits + incr_stats.obj_misses,
            static_cast<uint32_t>(split_v2->units.size()));

  {
    auto mh_incr = NativeModelHandle::Load(*compiled_incr, emit_opts.model_prefix);
    ASSERT_TRUE(mh_incr.has_value()) << mh_incr.error().Format();
    VerifyNativeBitExactAgainstTrace(*mh_incr, *d_edit, stim, trace_edit, "incremental");
  }

  // 4. Fused monolithic `CompileNativeEmbedLibraryCached` cold + warm hit parity.
  auto fused = EmitNativeFusedModel(*d_base, tmp.dir / "emit_fused", emit_opts);
  ASSERT_TRUE(fused.has_value()) << fused.error().Format();
  NativeCompileCacheStats fused_cold{};
  const std::filesystem::path lib_fused = NativeLibPath(tmp.dir / "out", "tiles_fused");
  auto fc = CompileNativeEmbedLibraryCached(*fused, lib_fused, cache_opts, &fused_cold);
  ASSERT_TRUE(fc.has_value()) << fc.error().Format();
  EXPECT_FALSE(fused_cold.linked_so_hit);
  EXPECT_EQ(fused_cold.obj_misses, 1u);

  NativeCompileCacheStats fused_warm{};
  auto fw = CompileNativeEmbedLibraryCached(*fused, lib_fused, cache_opts, &fused_warm);
  ASSERT_TRUE(fw.has_value()) << fw.error().Format();
  EXPECT_TRUE(fused_warm.linked_so_hit);
  EXPECT_EQ(fused_warm.obj_misses, 0u);
}

TEST(SvppNativeSoCacheTest, CorruptCasEntriesSelfHealCleanly) {
  ScopedTempDir tmp("corrupt_cas");
  const std::filesystem::path cas_dir = tmp.dir / "cas";
  const NativeCacheOptions cache_opts{.cache_dir = cas_dir, .disable_cache = false, .compile_jobs = 2u};
  const auto stim = Make18CycleStimulus();

  auto design = CompileString("tiles_corrupt.sv", MakeMultiTileSv(false));
  ASSERT_TRUE(design.has_value()) << design.error().Format();
  const SignalTrace expected = RunKernelReferenceTrace(*design, stim);

  const NativeCodegenOptions emit_opts{.mode = NativeCodegenMode::kFused4State,
                                       .model_prefix = "svpp_model"};
  auto split = EmitNativeSplitModel(*design, tmp.dir / "emit", emit_opts);
  ASSERT_TRUE(split.has_value()) << split.error().Format();

  const std::filesystem::path lib_out = NativeLibPath(tmp.dir / "out", "corrupt_test");
  NativeCompileCacheStats st0{};
  ASSERT_TRUE(CompileNativeSplitLibraryCached(*split, lib_out, cache_opts, &st0).has_value());
  EXPECT_FALSE(st0.linked_so_hit);

  // A. Corrupt cached `.so`/`.dylib` blob in `"native_so"`.
  const auto so_entries = FindCasEntries(cas_dir, "native_so");
  ASSERT_EQ(so_entries.size(), 1u);
  {
    std::ofstream ofs(so_entries.front(), std::ios::binary | std::ios::trunc);
    ofs << "corrupt_zstd_so_payload";
  }

  NativeCompileCacheStats st_so_heal{};
  auto res_so_heal = CompileNativeSplitLibraryCached(*split, lib_out, cache_opts, &st_so_heal);
  ASSERT_TRUE(res_so_heal.has_value()) << res_so_heal.error().Format();
  EXPECT_FALSE(st_so_heal.linked_so_hit);
  EXPECT_EQ(st_so_heal.obj_hits, static_cast<uint32_t>(split->units.size()));
  EXPECT_EQ(st_so_heal.obj_misses, 0u);
  {
    auto mh = NativeModelHandle::Load(*res_so_heal, emit_opts.model_prefix);
    ASSERT_TRUE(mh.has_value()) << mh.error().Format();
    VerifyNativeBitExactAgainstTrace(*mh, *design, stim, expected, "so_corrupt_healed");
  }

  // B. Remove `"native_so"` and corrupt one cached `.o` blob in `"native_obj"`.
  std::error_code ec;
  std::filesystem::remove_all(cas_dir / "native_so", ec);
  const auto obj_entries = FindCasEntries(cas_dir, "native_obj");
  ASSERT_GE(obj_entries.size(), 2u);
  {
    std::ofstream ofs(obj_entries.front(), std::ios::binary | std::ios::trunc);
    ofs << "truncated_corrupt_obj";
  }

  NativeCompileCacheStats st_obj_heal{};
  auto res_obj_heal = CompileNativeSplitLibraryCached(*split, lib_out, cache_opts, &st_obj_heal);
  ASSERT_TRUE(res_obj_heal.has_value()) << res_obj_heal.error().Format();
  EXPECT_FALSE(st_obj_heal.linked_so_hit);
  EXPECT_EQ(st_obj_heal.obj_misses, 1u);
  EXPECT_EQ(st_obj_heal.obj_hits, static_cast<uint32_t>(split->units.size()) - 1u);
  {
    auto mh = NativeModelHandle::Load(*res_obj_heal, emit_opts.model_prefix);
    ASSERT_TRUE(mh.has_value()) << mh.error().Format();
    VerifyNativeBitExactAgainstTrace(*mh, *design, stim, expected, "obj_corrupt_healed");
  }

  // C. Remove `"native_so"` and overwrite one `.o` entry with a BLAKE3-enveloped Zstd frame of
  //    garbage bytes (bypasses envelope & Zstd, caught by binary header validation).
  std::filesystem::remove_all(cas_dir / "native_so", ec);
  const std::string bogus = "NOT_A_MACHO_OR_ELF_OBJECT_FILE";
  auto bogus_zst = svpp::cache::ZstdCompress(
      std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(bogus.data()), bogus.size()));
  ASSERT_TRUE(bogus_zst.has_value());
  const std::vector<uint8_t> bogus_env = svpp::cache::WrapFlatBufferEnvelope(*bogus_zst);
  {
    std::ofstream ofs(obj_entries.back(), std::ios::binary | std::ios::trunc);
    ofs.write(reinterpret_cast<const char*>(bogus_env.data()),
              static_cast<std::streamsize>(bogus_env.size()));
  }

  NativeCompileCacheStats st_magic_heal{};
  auto res_magic_heal =
      CompileNativeSplitLibraryCached(*split, lib_out, cache_opts, &st_magic_heal);
  ASSERT_TRUE(res_magic_heal.has_value()) << res_magic_heal.error().Format();
  EXPECT_FALSE(st_magic_heal.linked_so_hit);
  EXPECT_EQ(st_magic_heal.obj_misses, 1u);
  {
    auto mh = NativeModelHandle::Load(*res_magic_heal, emit_opts.model_prefix);
    ASSERT_TRUE(mh.has_value()) << mh.error().Format();
    VerifyNativeBitExactAgainstTrace(*mh, *design, stim, expected, "obj_magic_healed");
  }

  // D. Poison `"native_so"` with (1) a 4-byte Mach-O/ELF magic stub and (2) a valid `.o` object
  //    binary (wrong filetype MH_OBJECT/ET_REL) inside a valid BLAKE3+Zstd envelope; both must
  //    fail `IsPlausibleNativeBinary(..., true)` and self-heal by re-linking cleanly.
  const auto so_entries2 = FindCasEntries(cas_dir, "native_so");
  ASSERT_EQ(so_entries2.size(), 1u);
  {
#ifdef __APPLE__
    const std::array<uint8_t, 4> magic_stub = {0xCFu, 0xFAu, 0xEDu, 0xFEu};
#elif defined(_WIN32)
    const std::array<uint8_t, 4> magic_stub = {'M', 'Z', 0x90u, 0x00u};
#else
    const std::array<uint8_t, 4> magic_stub = {0x7Fu, 'E', 'L', 'F'};
#endif
    auto stub_zst = svpp::cache::ZstdCompress(magic_stub);
    ASSERT_TRUE(stub_zst.has_value());
    const std::vector<uint8_t> stub_env = svpp::cache::WrapFlatBufferEnvelope(*stub_zst);
    std::ofstream ofs(so_entries2.front(), std::ios::binary | std::ios::trunc);
    ofs.write(reinterpret_cast<const char*>(stub_env.data()),
              static_cast<std::streamsize>(stub_env.size()));
  }
  NativeCompileCacheStats st_stub_heal{};
  auto res_stub_heal =
      CompileNativeSplitLibraryCached(*split, lib_out, cache_opts, &st_stub_heal);
  ASSERT_TRUE(res_stub_heal.has_value()) << res_stub_heal.error().Format();
  EXPECT_FALSE(st_stub_heal.linked_so_hit);
  EXPECT_EQ(st_stub_heal.obj_hits, static_cast<uint32_t>(split->units.size()));
  EXPECT_EQ(st_stub_heal.obj_misses, 0u);
  {
    auto mh = NativeModelHandle::Load(*res_stub_heal, emit_opts.model_prefix);
    ASSERT_TRUE(mh.has_value()) << mh.error().Format();
    VerifyNativeBitExactAgainstTrace(*mh, *design, stim, expected, "so_stub_healed");
  }

  // Copy an intact enveloped `.o` file over the `"native_so"` entry (wrong binary filetype).
  {
    std::ifstream ifs(obj_entries.front(), std::ios::binary);
    const std::vector<uint8_t> obj_disk((std::istreambuf_iterator<char>(ifs)),
                                        std::istreambuf_iterator<char>());
    ASSERT_GT(obj_disk.size(), svpp::cache::kFlatBufferEnvelopeBytes);
    std::ofstream ofs(so_entries2.front(), std::ios::binary | std::ios::trunc);
    ofs.write(reinterpret_cast<const char*>(obj_disk.data()),
              static_cast<std::streamsize>(obj_disk.size()));
  }
  NativeCompileCacheStats st_wrong_type_heal{};
  auto res_wrong_type_heal =
      CompileNativeSplitLibraryCached(*split, lib_out, cache_opts, &st_wrong_type_heal);
  ASSERT_TRUE(res_wrong_type_heal.has_value()) << res_wrong_type_heal.error().Format();
  EXPECT_FALSE(st_wrong_type_heal.linked_so_hit);
  EXPECT_EQ(st_wrong_type_heal.obj_hits, static_cast<uint32_t>(split->units.size()));
  EXPECT_EQ(st_wrong_type_heal.obj_misses, 0u);
  {
    auto mh = NativeModelHandle::Load(*res_wrong_type_heal, emit_opts.model_prefix);
    ASSERT_TRUE(mh.has_value()) << mh.error().Format();
    VerifyNativeBitExactAgainstTrace(*mh, *design, stim, expected, "so_wrong_type_healed");
  }

  // E. Disable-cache option bypasses CAS cleanly.
  NativeCacheOptions disabled_opts = cache_opts;
  disabled_opts.disable_cache = true;
  NativeCompileCacheStats st_disabled{};
  auto res_disabled =
      CompileNativeSplitLibraryCached(*split, lib_out, disabled_opts, &st_disabled);
  ASSERT_TRUE(res_disabled.has_value()) << res_disabled.error().Format();
  EXPECT_FALSE(st_disabled.linked_so_hit);
  EXPECT_EQ(st_disabled.obj_hits, 0u);
  EXPECT_EQ(st_disabled.obj_misses, static_cast<uint32_t>(split->units.size()));
}

}  // namespace
