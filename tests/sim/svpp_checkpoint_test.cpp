#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include "svpp/frontend/lower.hpp"
#include "svpp/sim/checkpoint.hpp"
#include "svpp/sim/kernel.hpp"

namespace {

using namespace svpp;
using namespace svpp::sim;

struct TempDir {
  std::filesystem::path dir;
  explicit TempDir(const std::string& tag) {
    dir = std::filesystem::temp_directory_path() / ("svpp_ckpt_test_" + tag);
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir);
  }
  ~TempDir() {
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
  }
};

TEST(SvppCheckpointTest, BitIdenticalRestartAcrossMemoryForcesAndPrng) {
  TempDir tmp("bit_identical");
  const std::string sv = R"(
module top;
  logic clk = 0;
  logic [7:0] idx = 0;
  logic [15:0] acc = 0;
  logic [7:0] override_sig = 8'h11;
  logic [15:0] mem [0:15];

  always #5 clk = ~clk;

  always @(posedge clk) begin
    mem[idx[3:0]] <= {8'hA0, idx} ^ acc;
    acc <= acc + {8'h00, idx} + {8'h00, override_sig};
    idx <= idx + 8'd1;
    $display("t=%0t idx=%0d acc=%0h ov=%0h", $time, idx, acc, override_sig);
  end

  initial begin
    #100;
    $display("END idx=%0d acc=%0h mem3=%0h", idx, acc, mem[3]);
    $finish;
  end
endmodule
)";
  auto design = frontend::CompileString("ckpt_design.sv", sv);
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  // 1. Uninterrupted reference run (with force applied at t=20 and released at t=60).
  std::string ref_stdout;
  StateBuffer ref_state;
  uint64_t ref_prng_after = 0;
  {
    RunOptions opts;
    opts.prng_seed = 0x12345678ULL;
    Kernel ref(*design, opts);
    ASSERT_TRUE(ref.RunUntil(20).has_value());
    ASSERT_TRUE(ref.ForceSignal("top.override_sig", Logic4::FromU64(8, 0x55u)).has_value());
    (void)ref.NextPrng();
    (void)ref.NextPrng();
    ASSERT_TRUE(ref.RunUntil(60).has_value());
    ASSERT_TRUE(ref.ReleaseSignal("top.override_sig").has_value());
    auto fin = ref.Run();
    ASSERT_TRUE(fin.has_value()) << fin.error().Format();
    ref_stdout = fin->stdout_text;
    ref_state = ref.State();
    ref_prng_after = ref.NextPrng();
  }

  // 2. Interrupted run: save checkpoint at t=40 (while force is ACTIVE!), then restart in a
  // brand-new Kernel instance compiled from scratch!
  const auto ckpt_path = tmp.dir / "mid.ckpt";
  std::string part1_stdout;
  {
    RunOptions opts;
    opts.prng_seed = 0x12345678ULL;
    Kernel k1(*design, opts);
    ASSERT_TRUE(k1.RunUntil(20).has_value());
    ASSERT_TRUE(k1.ForceSignal("top.override_sig", Logic4::FromU64(8, 0x55u)).has_value());
    (void)k1.NextPrng();
    (void)k1.NextPrng();
    auto mid = k1.RunUntil(40);
    ASSERT_TRUE(mid.has_value()) << mid.error().Format();
    part1_stdout = mid->stdout_text;
    ASSERT_TRUE(k1.SaveCheckpoint(ckpt_path).has_value());
  }

  // Verify JSON metadata inspection works without loading full kernel.
  auto meta = InspectCheckpoint(ckpt_path);
  ASSERT_TRUE(meta.has_value()) << meta.error().Format();
  EXPECT_EQ(meta->time, 40u);
  EXPECT_EQ(meta->forced_count, 1u);
  EXPECT_NE(meta->raw_json.find("svpp.checkpoint/1"), std::string::npos);

  // Restart in a completely fresh compiled SimDesign + fresh Kernel!
  auto design2 = frontend::CompileString("ckpt_design.sv", sv);
  ASSERT_TRUE(design2.has_value());
  Kernel k2(*design2);
  ASSERT_TRUE(k2.LoadCheckpoint(ckpt_path).has_value());
  EXPECT_EQ(k2.CurrentTime(), 40u);
  EXPECT_EQ(k2.ActiveForces().size(), 1u);
  ASSERT_TRUE(k2.RunUntil(60).has_value());
  ASSERT_TRUE(k2.ReleaseSignal("top.override_sig").has_value());
  auto res2 = k2.Run();
  ASSERT_TRUE(res2.has_value()) << res2.error().Format();

  // Combined stdout, final signals, active forces, all 16 memory elements, and PRNG must match!
  EXPECT_EQ(part1_stdout + res2->stdout_text, ref_stdout);
  ASSERT_EQ(k2.State().SignalCount(), ref_state.SignalCount());
  for (size_t i = 0; i < ref_state.SignalCount(); ++i) {
    const SignalId sid(static_cast<uint32_t>(i));
    EXPECT_EQ(k2.State().ReadEffective(sid).value(), ref_state.ReadEffective(sid).value());
    EXPECT_EQ(k2.State().ReadDriven(sid).value(), ref_state.ReadDriven(sid).value());
    EXPECT_EQ(k2.State().IsForced(sid), ref_state.IsForced(sid));
  }
  ASSERT_EQ(k2.State().ArrayCount(), ref_state.ArrayCount());
  for (size_t ai = 0; ai < ref_state.ArrayCount(); ++ai) {
    const ArrayId aid(static_cast<uint32_t>(ai));
    const uint32_t elems = design->arrays[ai].total_elems;
    for (uint32_t e = 0; e < elems; ++e) {
      EXPECT_EQ(k2.State().ReadArrayElem(aid, e).value(), ref_state.ReadArrayElem(aid, e).value());
    }
  }
  EXPECT_EQ(k2.NextPrng(), ref_prng_after);
}

TEST(SvppCheckpointTest, RejectsCorruptedAndMismatchedCheckpointsSafely) {
  TempDir tmp("corrupt");
  auto d1 = frontend::CompileString(
      "a.sv", "module top; logic [7:0] a = 1; initial #10 $finish; endmodule");
  auto d2 = frontend::CompileString(
      "b.sv", "module top; logic [15:0] b = 2; initial #10 $finish; endmodule");
  ASSERT_TRUE(d1.has_value());
  ASSERT_TRUE(d2.has_value());

  const auto ckpt = tmp.dir / "a.ckpt";
  Kernel k1(*d1);
  ASSERT_TRUE(k1.RunUntil(5).has_value());
  ASSERT_TRUE(k1.SaveCheckpoint(ckpt).has_value());

  // 1. Mismatched design must be rejected cleanly.
  Kernel k2(*d2);
  EXPECT_FALSE(k2.LoadCheckpoint(ckpt).has_value());

  // 2. Bit-flipped checkpoint must fail integrity checksum.
  std::ifstream vf(ckpt, std::ios::binary);
  std::vector<uint8_t> raw((std::istreambuf_iterator<char>(vf)), std::istreambuf_iterator<char>());
  ASSERT_GT(raw.size(), 64u);
  raw[raw.size() / 2u] ^= 0x5Au;
  const auto bad = tmp.dir / "bad.ckpt";
  std::ofstream out(bad, std::ios::binary);
  out.write(reinterpret_cast<const char*>(raw.data()), static_cast<std::streamsize>(raw.size()));
  out.close();

  Kernel k1b(*d1);
  EXPECT_FALSE(k1b.LoadCheckpoint(bad).has_value());
  EXPECT_FALSE(InspectCheckpoint(bad).has_value());

  // 3. Truncated checkpoint must fail safely.
  const auto trunc = tmp.dir / "trunc.ckpt";
  std::ofstream tout(trunc, std::ios::binary);
  tout.write(reinterpret_cast<const char*>(raw.data()), 24);
  tout.close();
  EXPECT_FALSE(k1b.LoadCheckpoint(trunc).has_value());
}

TEST(SvppCheckpointTest, SaveCheckpointCreatesMissingParentDirectories) {
  TempDir tmp("ckpt_nested_parent");
  auto design = frontend::CompileString(
      "ckpt_nested.sv", "module top; logic [7:0] v = 8'h5A; initial #10 $finish; endmodule\n");
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  const auto nested_ckpt = tmp.dir / "a" / "b" / "c" / "state.ckpt";
  Kernel k1(*design);
  ASSERT_TRUE(k1.RunUntil(5).has_value());
  auto save_st = k1.SaveCheckpoint(nested_ckpt);
  ASSERT_TRUE(save_st.has_value()) << save_st.error().Format();
  EXPECT_TRUE(std::filesystem::exists(nested_ckpt));

  Kernel k2(*design);
  auto load_st = k2.LoadCheckpoint(nested_ckpt);
  ASSERT_TRUE(load_st.has_value()) << load_st.error().Format();
  EXPECT_EQ(k2.CurrentTime(), 5u);
}

TEST(SvppCheckpointTest, ConfigurableMaxCheckpointBytesEnforcedAndUnlimitedAllowed) {
  TempDir tmp("max_ckpt_bytes");
  auto design = frontend::CompileString("ckpt_cap.sv", R"sv(
module top;
  logic [31:0] mem [0:255];
  logic [7:0] tag = 8'hA5;
  initial begin
    for (int i = 0; i < 256; i++) mem[i] = i * 3 + 7;
    #10;
    $display("TAG=%02x MEM10=%0d", tag, mem[10]);
    $finish;
  end
endmodule
)sv");
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  const auto rejected_ckpt = tmp.dir / "too_small.ckpt";
  const auto full_ckpt = tmp.dir / "full.ckpt";

  // 1. Custom small cap rejects SaveCheckpoint with kResourceLimit without writing the file.
  {
    RunOptions small_opts;
    small_opts.max_checkpoint_bytes = 512u;
    Kernel k(*design, small_opts);
    ASSERT_TRUE(k.RunUntil(5u).has_value());
    const auto st = k.SaveCheckpoint(rejected_ckpt);
    ASSERT_FALSE(st.has_value());
    EXPECT_EQ(st.error().code, ErrorCode::kResourceLimit);
    EXPECT_FALSE(std::filesystem::exists(rejected_ckpt));
  }

  // 2. Default 4 GiB cap succeeds on save and load.
  {
    RunOptions def_opts;
    EXPECT_EQ(def_opts.max_checkpoint_bytes, 4ULL * 1024ULL * 1024ULL * 1024ULL);
    Kernel k_save(*design, def_opts);
    ASSERT_TRUE(k_save.RunUntil(5u).has_value());
    const auto save_st = k_save.SaveCheckpoint(full_ckpt);
    ASSERT_TRUE(save_st.has_value()) << save_st.error().Format();

    Kernel k_load(*design, def_opts);
    const auto load_st = k_load.LoadCheckpoint(full_ckpt);
    ASSERT_TRUE(load_st.has_value()) << load_st.error().Format();
    const auto res = k_load.Run();
    ASSERT_TRUE(res.has_value()) << res.error().Format();
    EXPECT_EQ(res->stdout_text, "TAG=a5 MEM10=37\n");
  }

  // 3. Loading or inspecting the valid checkpoint with a too-small cap fails with kResourceLimit.
  {
    RunOptions small_opts;
    small_opts.max_checkpoint_bytes = 512u;
    Kernel k_small(*design, small_opts);
    const auto load_st = k_small.LoadCheckpoint(full_ckpt);
    ASSERT_FALSE(load_st.has_value());
    EXPECT_EQ(load_st.error().code, ErrorCode::kResourceLimit);

    const auto insp_st = InspectCheckpoint(full_ckpt, 512u);
    ASSERT_FALSE(insp_st.has_value());
    EXPECT_EQ(insp_st.error().code, ErrorCode::kResourceLimit);
  }

  // 4. Setting max_checkpoint_bytes = 0 (unlimited) succeeds on both save and load.
  {
    const auto unlim_ckpt = tmp.dir / "unlimited.ckpt";
    RunOptions unlim_opts;
    unlim_opts.max_checkpoint_bytes = 0u;
    Kernel k_save(*design, unlim_opts);
    ASSERT_TRUE(k_save.RunUntil(5u).has_value());
    ASSERT_TRUE(k_save.SaveCheckpoint(unlim_ckpt).has_value());

    const auto insp_st = InspectCheckpoint(unlim_ckpt, 0u);
    ASSERT_TRUE(insp_st.has_value()) << insp_st.error().Format();

    Kernel k_load(*design, unlim_opts);
    ASSERT_TRUE(k_load.LoadCheckpoint(unlim_ckpt).has_value());
    const auto res = k_load.Run();
    ASSERT_TRUE(res.has_value()) << res.error().Format();
    EXPECT_EQ(res->stdout_text, "TAG=a5 MEM10=37\n");
  }
}

}  // namespace
