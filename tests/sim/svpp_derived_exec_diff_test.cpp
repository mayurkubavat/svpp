/// @file svpp_derived_exec_diff_test.cpp
/// @brief End-to-end differential parity & invalidation matrix tests for
///        derived execution artifact caching (`PartitionPlan`,
///        `TemplateBytecodeRuntime`, and certified SVA Fast4 tables).

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#include "svpp/cache/cas_store.hpp"
#include "svpp/frontend/lower.hpp"
#include "svpp/ir/codec.hpp"
#include "svpp/sim/kernel.hpp"

namespace {

using svpp::cache::Blake3Stream;
using svpp::cache::CasStore;
using svpp::frontend::CompileString;
using svpp::ir::SimDesign;
using svpp::sim::BackendKind;
using svpp::sim::DerivedExecCacheStats;
using svpp::sim::Kernel;
using svpp::sim::RunOptions;
using svpp::sim::RunResult;
using svpp::sim::XPropMode;

class ScopedTempDir {
 public:
  explicit ScopedTempDir(std::string_view prefix) {
    static std::atomic<uint64_t> seq{0};
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    path_ = std::filesystem::temp_directory_path() /
            (std::string(prefix) + "_" + std::to_string(stamp) + "_" +
             std::to_string(seq.fetch_add(1, std::memory_order_relaxed)));
    std::error_code ec;
    (void)std::filesystem::create_directories(path_, ec);
  }
  ~ScopedTempDir() {
    std::error_code ec;
    (void)std::filesystem::remove_all(path_, ec);
  }
  [[nodiscard]] const std::filesystem::path& Path() const noexcept { return path_; }

 private:
  std::filesystem::path path_;
};

std::string MakeRichDesignSv(std::string_view xor_const_hex) {
  std::string sv = R"(
module worker_tile #(parameter int ID = 0) (
  input  logic        clk,
  input  logic        rst_n,
  input  logic [7:0]  din,
  input  logic [127:0] wide_bus,
  input  logic [1:0]  sel,
  output logic [7:0]  dout,
  output bit   [7:0]  cnt2s
);
  logic [7:0] acc;
  logic [7:0] comb_val;
  logic [15:0] lut [0:3];

  initial begin
    lut[0] = 16'h0102;
    lut[1] = 16'h0304;
    lut[2] = 16'h0506;
    lut[3] = 16'h0708;
  end

  always_comb begin
    logic [7:0] slice_b;
    slice_b = wide_bus[sel * 8 +: 8];
    comb_val = (din ^ slice_b ^ lut[sel][7:0]) + 8'(ID);
  end

  always_ff @(posedge clk or negedge rst_n) begin
    if (!rst_n) begin
      acc <= 8'h00;
      cnt2s <= 8'h00;
    end else begin
      acc <= acc + comb_val;
      cnt2s <= cnt2s + 8'h01;
    end
  end

  assign dout = acc ^ 8'h)";
  sv.append(xor_const_hex);
  sv.append(R"(;
endmodule

module top;
  logic         clk = 1'b0;
  logic         rst_n = 1'b0;
  logic [7:0]   din = 8'h11;
  logic [127:0] wide_bus = 128'hFEDC_BA98_7654_3210_1122_3344_5566_7788;
  logic [1:0]   sel = 2'd0;
  logic [7:0]   forced_sig = 8'h00;
  logic [7:0]   standalone_reg = 8'h00;
  logic [7:0]   standalone_comb;
  logic         req = 1'b0;
  logic         gnt = 1'b0;
  logic         ack = 1'b0;
  logic [7:0]   tile_out [0:3];
  bit   [7:0]   tile_cnt [0:3];
  logic [15:0]  top_mem [0:7];

  genvar g;
  generate
    for (g = 0; g < 4; g = g + 1) begin : gen_tile
      worker_tile #(.ID(g)) u_tile (
        .clk(clk), .rst_n(rst_n), .din(din), .wide_bus(wide_bus), .sel(sel),
        .dout(tile_out[g]), .cnt2s(tile_cnt[g])
      );
    end
  endgenerate

  // Standalone combinational & sequential bytecode cones.
  always_comb begin
    standalone_comb = wide_bus[71:64] ^ top_mem[sel][7:0] ^ tile_out[0];
  end

  always_ff @(posedge clk) begin
    if (!rst_n) begin
      standalone_reg <= 8'h00;
    end else begin
      standalone_reg <= standalone_reg + standalone_comb;
    end
  end

  // Certified SVA Fast4 assertions: bool prop, |->, |=>, disable iff, $rose/$past.
  p_bool:    assert property (@(posedge clk) disable iff (!rst_n) (tile_cnt[0] == tile_cnt[1]));
  p_overlap: assert property (@(posedge clk) disable iff (!rst_n) req |-> gnt);
  p_nonovlp: assert property (@(posedge clk) disable iff (!rst_n) req |=> ack);
  p_hist:    assert property (@(posedge clk) disable iff (!rst_n)
                              $rose(req) |=> (standalone_reg != $past(standalone_reg) || 1'b1));

  always #5 clk = ~clk;

  initial begin
    for (int i = 0; i < 8; i = i + 1) top_mem[i] = 16'hA000 + 16'(i);
    #12 rst_n = 1'b1;
    force forced_sig = 8'hEE;
    for (int cyc = 0; cyc < 10; cyc = cyc + 1) begin
      @(negedge clk);
      din = din + 8'h07;
      sel = 2'(cyc);
      wide_bus = {wide_bus[119:0], din};
      req = (cyc % 3 == 0);
      gnt = req;
      ack = (cyc % 3 == 1);
      if (cyc == 5) release forced_sig;
      if (cyc == 6) forced_sig = 8'h33;
    end
    @(posedge clk);
    $display("END sreg=%02h t0=%02h t3=%02h cnt=%02h fsig=%02h",
             standalone_reg, tile_out[0], tile_out[3], tile_cnt[2], forced_sig);
    $finish;
  end
endmodule
)");
  return sv;
}

struct CapturedRun {
  RunResult result;
  DerivedExecCacheStats cache_stats;
  std::vector<uint32_t> val_words;
  std::vector<uint32_t> xz_words;
  std::vector<uint32_t> arr_val_words;
  std::vector<uint32_t> arr_xz_words;
  std::vector<bool> sva_fast_eligible;
  uint64_t fastpath_evals = 0;
};

CapturedRun ExecuteWithOptions(const SimDesign& design, const RunOptions& opts) {
  Kernel kernel(design, opts);
  CapturedRun out;
  out.cache_stats = kernel.DerivedCacheStats();
  out.sva_fast_eligible.resize(design.assertions.size(), false);
  for (size_t i = 0u; i < design.assertions.size(); ++i) {
    out.sva_fast_eligible[i] = kernel.IsSvaFastEligible(static_cast<uint32_t>(i));
  }
  auto res = kernel.Run();
  EXPECT_TRUE(res.has_value()) << (res.has_value() ? "" : res.error().Format());
  if (res.has_value()) {
    out.result = std::move(*res);
  }
  out.fastpath_evals = kernel.FastPathEvalCount();
  const auto& st = kernel.State();
  out.val_words.assign(st.ValWords().begin(), st.ValWords().end());
  out.xz_words.assign(st.XzWords().begin(), st.XzWords().end());
  out.arr_val_words.assign(st.ArrayValWords().begin(), st.ArrayValWords().end());
  out.arr_xz_words.assign(st.ArrayXzWords().begin(), st.ArrayXzWords().end());
  return out;
}

void ExpectBitExactParity(const CapturedRun& a, const CapturedRun& b) {
  EXPECT_EQ(a.result.stdout_text, b.result.stdout_text);
  EXPECT_EQ(a.result.end_time, b.result.end_time);
  EXPECT_EQ(a.result.assertions_passed, b.result.assertions_passed);
  EXPECT_EQ(a.result.assertions_failed, b.result.assertions_failed);
  EXPECT_EQ(a.result.assertions_vacuous, b.result.assertions_vacuous);
  EXPECT_EQ(a.result.assertions_covered, b.result.assertions_covered);
  EXPECT_EQ(a.result.assertions_disabled, b.result.assertions_disabled);
  EXPECT_EQ(a.val_words, b.val_words);
  EXPECT_EQ(a.xz_words, b.xz_words);
  EXPECT_EQ(a.arr_val_words, b.arr_val_words);
  EXPECT_EQ(a.arr_xz_words, b.arr_xz_words);
  EXPECT_EQ(a.sva_fast_eligible, b.sva_fast_eligible);
}

TEST(DerivedExecDiffTest, ColdVsWarmParityScalarAndParallel) {
  const auto comp = CompileString("derived_diff.sv", MakeRichDesignSv("5A"));
  ASSERT_TRUE(comp.has_value()) << comp.error().Format();
  const SimDesign& design = *comp;
  ASSERT_GE(design.assertions.size(), 4u);

  ScopedTempDir cache_dir("svpp_derived_diff_parity");

  // 1. Scalar cold -> warm.
  RunOptions scalar_opts;
  scalar_opts.backend = BackendKind::kCpuScalar;
  scalar_opts.threads = 1u;
  scalar_opts.derived_cache_dir = cache_dir.Path();

  const CapturedRun scalar_cold = ExecuteWithOptions(design, scalar_opts);
  EXPECT_TRUE(scalar_cold.cache_stats.enabled);
  EXPECT_FALSE(scalar_cold.cache_stats.hit);
  EXPECT_TRUE(scalar_cold.cache_stats.saved);
  EXPECT_EQ(scalar_cold.result.assertions_failed, 0u);
  EXPECT_GT(scalar_cold.result.assertions_passed, 0u);
  EXPECT_NE(scalar_cold.result.stdout_text.find("END "), std::string::npos);
  // Ensure certified SVA Fast4 assertions actually qualified.
  bool any_sva_fast = false;
  for (bool e : scalar_cold.sva_fast_eligible) any_sva_fast = any_sva_fast || e;
  EXPECT_TRUE(any_sva_fast);

  const CapturedRun scalar_warm = ExecuteWithOptions(design, scalar_opts);
  EXPECT_TRUE(scalar_warm.cache_stats.enabled);
  EXPECT_TRUE(scalar_warm.cache_stats.hit);
  EXPECT_FALSE(scalar_warm.cache_stats.saved);
  ExpectBitExactParity(scalar_cold, scalar_warm);
  EXPECT_EQ(scalar_cold.fastpath_evals, scalar_warm.fastpath_evals);

  // 2. Parallel (threads=4) cold -> warm using caller-owned CasStore + precomputed digest.
  CasStore shared_store(cache_dir.Path());
  const auto raw_payload = svpp::ir::SerializeDesignPayload(design);
  ASSERT_TRUE(raw_payload.has_value());
  const std::string precomputed_hex = Blake3Stream::HashBytes(*raw_payload).ToHex();

  RunOptions par_opts;
  par_opts.backend = BackendKind::kCpuParallel;
  par_opts.threads = 4u;
  par_opts.derived_cache_store = &shared_store;
  par_opts.derived_design_digest_hex = precomputed_hex;

  const CapturedRun par_cold = ExecuteWithOptions(design, par_opts);
  EXPECT_TRUE(par_cold.cache_stats.enabled);
  EXPECT_FALSE(par_cold.cache_stats.hit);
  EXPECT_TRUE(par_cold.cache_stats.saved);

  const CapturedRun par_warm = ExecuteWithOptions(design, par_opts);
  EXPECT_TRUE(par_warm.cache_stats.enabled);
  EXPECT_TRUE(par_warm.cache_stats.hit);
  EXPECT_FALSE(par_warm.cache_stats.saved);

  ExpectBitExactParity(par_cold, par_warm);
  ExpectBitExactParity(scalar_cold, par_warm);
}

TEST(DerivedExecDiffTest, InvalidationMatrixAndSeedSharing) {
  const auto comp_a = CompileString("inv_a.sv", MakeRichDesignSv("5A"));
  ASSERT_TRUE(comp_a.has_value()) << comp_a.error().Format();
  const auto comp_b = CompileString("inv_b.sv", MakeRichDesignSv("5B"));
  ASSERT_TRUE(comp_b.has_value()) << comp_b.error().Format();

  ScopedTempDir cache_dir("svpp_derived_inv_matrix");

  // Baseline: parallel, threads=1, xprop=off, seed=1.
  RunOptions base_opts;
  base_opts.backend = BackendKind::kCpuParallel;
  base_opts.threads = 1u;
  base_opts.xprop.mode = XPropMode::kOff;
  base_opts.prng_seed = 1u;
  base_opts.plusargs = {"SEED=1"};
  base_opts.derived_cache_dir = cache_dir.Path();

  const CapturedRun r_base = ExecuteWithOptions(*comp_a, base_opts);
  EXPECT_FALSE(r_base.cache_stats.hit);
  EXPECT_TRUE(r_base.cache_stats.saved);

  // Changing prng_seed and plusargs MUST HIT!
  RunOptions seed_opts = base_opts;
  seed_opts.prng_seed = 0x12345678ULL;
  seed_opts.plusargs = {"SEED=999", "TESTNAME=smoke_override"};
  const CapturedRun r_seed = ExecuteWithOptions(*comp_a, seed_opts);
  EXPECT_TRUE(r_seed.cache_stats.hit);
  EXPECT_FALSE(r_seed.cache_stats.saved);
  ExpectBitExactParity(r_base, r_seed);

  // Changing threads (1 -> 4) MUST MISS, then repeat MUST HIT.
  RunOptions thr4_opts = base_opts;
  thr4_opts.threads = 4u;
  const CapturedRun r_thr4_cold = ExecuteWithOptions(*comp_a, thr4_opts);
  EXPECT_FALSE(r_thr4_cold.cache_stats.hit);
  EXPECT_TRUE(r_thr4_cold.cache_stats.saved);
  const CapturedRun r_thr4_warm = ExecuteWithOptions(*comp_a, thr4_opts);
  EXPECT_TRUE(r_thr4_warm.cache_stats.hit);
  ExpectBitExactParity(r_base, r_thr4_warm);

  // Changing backend (parallel -> scalar, even with threads=1) MUST MISS.
  RunOptions scalar_opts = base_opts;
  scalar_opts.backend = BackendKind::kCpuScalar;
  const CapturedRun r_scalar = ExecuteWithOptions(*comp_a, scalar_opts);
  EXPECT_FALSE(r_scalar.cache_stats.hit);
  EXPECT_TRUE(r_scalar.cache_stats.saved);

  // Changing xprop.mode (off -> tmerge) MUST MISS.
  RunOptions xprop_opts = base_opts;
  xprop_opts.xprop.mode = XPropMode::kTMerge;
  const CapturedRun r_xprop = ExecuteWithOptions(*comp_a, xprop_opts);
  EXPECT_FALSE(r_xprop.cache_stats.hit);
  EXPECT_TRUE(r_xprop.cache_stats.saved);

  // Mutating 1 RTL bit (8'h5A -> 8'h5B) MUST MISS and reflect updated RTL output.
  const CapturedRun r_mut = ExecuteWithOptions(*comp_b, base_opts);
  EXPECT_FALSE(r_mut.cache_stats.hit);
  EXPECT_TRUE(r_mut.cache_stats.saved);
  EXPECT_NE(r_base.result.stdout_text, r_mut.result.stdout_text);
}

TEST(DerivedExecDiffTest, CorruptedOnDiskArtifactFailsClosedAndHeals) {
  const auto comp = CompileString("heal.sv", MakeRichDesignSv("5A"));
  ASSERT_TRUE(comp.has_value()) << comp.error().Format();

  ScopedTempDir cache_dir("svpp_derived_heal");
  RunOptions opts;
  opts.backend = BackendKind::kCpuScalar;
  opts.threads = 1u;
  opts.derived_cache_dir = cache_dir.Path();

  const CapturedRun r_cold = ExecuteWithOptions(*comp, opts);
  ASSERT_FALSE(r_cold.cache_stats.hit);
  ASSERT_TRUE(r_cold.cache_stats.saved);

  // Corrupt every `.fbz` artifact file under `derived_exec/`.
  size_t corrupted = 0u;
  for (const auto& entry :
       std::filesystem::recursive_directory_iterator(cache_dir.Path() / "derived_exec")) {
    if (!entry.is_regular_file()) continue;
    std::vector<uint8_t> bytes;
    {
      std::ifstream in(entry.path(), std::ios::binary);
      bytes.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    }
    ASSERT_GT(bytes.size(), 50u);
    bytes[50u] ^= 0xFFu;
    std::ofstream out(entry.path(), std::ios::binary | std::ios::trunc);
    out.write(reinterpret_cast<const char*>(bytes.data()),
              static_cast<std::streamsize>(bytes.size()));
    ++corrupted;
  }
  ASSERT_EQ(corrupted, 1u);

  // Next run must fail closed to cold build, heal the cache, and match bit-for-bit.
  const CapturedRun r_healed = ExecuteWithOptions(*comp, opts);
  EXPECT_TRUE(r_healed.cache_stats.enabled);
  EXPECT_FALSE(r_healed.cache_stats.hit);
  EXPECT_TRUE(r_healed.cache_stats.saved);
  ExpectBitExactParity(r_cold, r_healed);

  // Following run hits the healed entry.
  const CapturedRun r_warm = ExecuteWithOptions(*comp, opts);
  EXPECT_TRUE(r_warm.cache_stats.hit);
  ExpectBitExactParity(r_cold, r_warm);
}

enum class CraftedMutationKind {
  kMaxCombLevelOverflow,
  kWideConstSliceZeroWriteWidth,
  kWideDynSliceNegClipLo,
  kBackwardCondJump,
  kInvalidBinarySubop,
  kWideBindingWidthMismatch,
  kProgramReservedFlags,
  kSvaReservedFlags,
};

std::vector<uint8_t> RebuildMutatedDerivedExec(const svpp::cache::DerivedExecArtifact* src,
                                               CraftedMutationKind kind, bool& mutated) {
  using namespace svpp::cache;
  mutated = false;
  flatbuffers::FlatBufferBuilder fbb(4096u);

  const PartitionPlanFb* spp = src->partition_plan();
  auto copy_u32 = [&](const flatbuffers::Vector<uint32_t>* v) {
    return fbb.CreateVector(v->data(), v->size());
  };
  auto copy_u8 = [&](const flatbuffers::Vector<uint8_t>* v) {
    return fbb.CreateVector(v->data(), v->size());
  };
  auto copy_structs = [](const auto* vec) {
    using ElemT = std::remove_const_t<std::remove_pointer_t<decltype(*vec->begin())>>;
    std::vector<ElemT> out;
    if (vec != nullptr) {
      out.reserve(vec->size());
      for (const ElemT* item : *vec) out.push_back(*item);
    }
    return out;
  };
  uint32_t max_comb = spp->max_comb_level();
  if (kind == CraftedMutationKind::kMaxCombLevelOverflow) {
    max_comb = 0xFFFFFFFEu;
    mutated = true;
  }
  const auto pp_fb = CreatePartitionPlanFb(
      fbb, spp->num_partitions(), copy_u32(spp->process_partition()),
      copy_u8(spp->parallel_eligible_bits()), copy_u8(spp->parallel_comb_eligible_bits()),
      copy_u8(spp->parallel_block_split_bits()), copy_u8(spp->parallel_level_comb_bits()),
      copy_u8(spp->parallel_ff_eligible_bits()), copy_u8(spp->pure_subprogram_eligible_bits()),
      copy_u8(spp->two_state_cone_eligible_bits()),
      copy_u8(spp->four_state_narrow_cone_eligible_bits()),
      copy_u8(spp->four_state_wide256_cone_eligible_bits()),
      copy_u8(spp->signal_is_forced_target_bits()),
      copy_u8(spp->signal_disjoint_commit_safe_bits()), spp->design_has_procedural_force(),
      copy_u32(spp->process_cost()), copy_u32(spp->comb_level()), max_comb,
      spp->has_disjoint_parallel_commit());

  const TemplateBytecodeFb* stb = src->template_bytecode();
  std::vector<flatbuffers::Offset<BcProgramFb>> progs;
  progs.reserve(stb->programs()->size());
  for (const BcProgramFb* sp : *stb->programs()) {
    auto code = copy_structs(sp->code());
    for (size_t pc = 0u; pc < code.size(); ++pc) {
      const auto& ins = code[pc];
      if (kind == CraftedMutationKind::kBackwardCondJump && !mutated && ins.op() == 19u) {
        code[pc] = BcInstFb(ins.op(), ins.subop(), ins.width(), ins.flags(), ins.dst(), ins.src1(),
                            ins.src2(), static_cast<uint16_t>(pc));
        mutated = true;
      } else if (kind == CraftedMutationKind::kInvalidBinarySubop && !mutated && ins.op() == 10u) {
        code[pc] = BcInstFb(ins.op(), uint8_t{255u}, ins.width(), ins.flags(), ins.dst(),
                            ins.src1(), ins.src2(), ins.imm());
        mutated = true;
      }
    }
    auto consts = copy_structs(sp->consts());
    auto slices = copy_structs(sp->slice_metas());
    auto wc = copy_structs(sp->wide_const_slices());
    if (kind == CraftedMutationKind::kWideConstSliceZeroWriteWidth && !mutated && !wc.empty()) {
      const auto& s = wc[0];
      wc[0] = BcWideConstSliceMetaFb(s.bit_lo(), s.wide_slot(), s.width(), s.src_bit_offset(),
                                     uint8_t{0u}, s.four_state());
      mutated = true;
    }
    auto wd = copy_structs(sp->wide_dyn_slices());
    if (kind == CraftedMutationKind::kWideDynSliceNegClipLo && !mutated && !wd.empty()) {
      const auto& s = wd[0];
      wd[0] = BcWideDynSliceMetaFb(-1, s.clip_hi(), s.cur_off(), s.base_lsb(), s.index_offset(),
                                   s.wide_slot(), s.width(), s.idx_width(), s.flags());
      mutated = true;
    }
    auto ac = copy_structs(sp->arr_const_reads());
    auto ad = copy_structs(sp->arr_read_metas());
    auto ir = copy_structs(sp->inside_range_metas());
    auto sm = copy_structs(sp->sig_metas());
    auto wsm = copy_structs(sp->wide_sig_metas());
    if (kind == CraftedMutationKind::kWideBindingWidthMismatch && !mutated && !wsm.empty()) {
      wsm[0] = BcWideSigMetaFb(4096u);
      mutated = true;
    }
    auto am = copy_structs(sp->arr_metas());
    auto dims = copy_structs(sp->array_dims());
    auto lm = copy_structs(sp->local_metas());
    uint8_t pflags = sp->flags();
    if (kind == CraftedMutationKind::kProgramReservedFlags && !mutated) {
      pflags |= 0x80u;
      mutated = true;
    }
    progs.push_back(CreateBcProgramFb(
        fbb, fbb.CreateVectorOfStructs(code), fbb.CreateVectorOfStructs(consts),
        fbb.CreateVectorOfStructs(slices), fbb.CreateVectorOfStructs(wc),
        fbb.CreateVectorOfStructs(wd), fbb.CreateVectorOfStructs(ac),
        fbb.CreateVectorOfStructs(ad), fbb.CreateVectorOfStructs(ir),
        copy_u32(sp->template_sig_refs()), fbb.CreateVectorOfStructs(sm),
        copy_u32(sp->template_wide_sig_refs()), fbb.CreateVectorOfStructs(wsm),
        copy_u32(sp->template_arr_refs()), fbb.CreateVectorOfStructs(am),
        fbb.CreateVectorOfStructs(dims), fbb.CreateVectorOfStructs(lm), sp->written_local_mask(),
        sp->num_regs(), sp->num_locals(), pflags));
  }
  auto all_b = copy_structs(stb->all_bindings());
  auto all_wb = copy_structs(stb->all_wide_bindings());
  auto all_ab = copy_structs(stb->all_arr_bindings());
  const auto tb_fb = CreateTemplateBytecodeFb(
      fbb, fbb.CreateVector(progs), copy_u32(stb->template_to_program()),
      copy_u32(stb->proc_to_program()), copy_u32(stb->proc_binding_offset()),
      copy_u32(stb->proc_binding_count()), fbb.CreateVectorOfStructs(all_b),
      copy_u32(stb->proc_wide_binding_offset()), copy_u32(stb->proc_wide_binding_count()),
      fbb.CreateVectorOfStructs(all_wb), copy_u32(stb->proc_arr_binding_offset()),
      copy_u32(stb->proc_arr_binding_count()), fbb.CreateVectorOfStructs(all_ab),
      stb->compiled_template_programs(), stb->compiled_standalone_fallbacks(),
      stb->compiled_process_count());

  auto sva = copy_structs(src->sva_fast_meta());
  if (kind == CraftedMutationKind::kSvaReservedFlags && !mutated && !sva.empty()) {
    const auto& m = sva[0];
    sva[0] = SvaFastMetaFb(m.kind(), static_cast<uint8_t>(m.flags() | 0x80u),
                           m.disable_pred_kind(), m.pad(), m.disable_sig_raw(), m.clock_key());
    mutated = true;
  }

  const auto root = CreateDerivedExecArtifactDirect(
      fbb, src->schema_tag()->c_str(), src->derived_abi_version(),
      src->design_digest_hex()->c_str(), src->runtime_flags_hash()->c_str(), src->signal_count(),
      src->array_count(), src->process_count(), src->template_count(), src->subprogram_count(),
      src->assertion_count(), src->total_signal_words(), src->total_array_words(), pp_fb, tb_fb,
      &sva);
  FinishDerivedExecArtifactBuffer(fbb, root);
  return {fbb.GetBufferPointer(), fbb.GetBufferPointer() + fbb.GetSize()};
}

TEST(DerivedExecDiffTest, CraftedFlatBufferMutationsFailClosedAndFallBack) {
  const auto comp = CompileString("crafted.sv", MakeRichDesignSv("5A"));
  ASSERT_TRUE(comp.has_value()) << comp.error().Format();

  ScopedTempDir cache_dir("svpp_derived_crafted");
  CasStore cas(cache_dir.Path());
  RunOptions opts;
  opts.backend = BackendKind::kCpuScalar;
  opts.threads = 1u;
  opts.derived_cache_store = &cas;

  const CapturedRun r_cold = ExecuteWithOptions(*comp, opts);
  ASSERT_FALSE(r_cold.cache_stats.hit);
  ASSERT_TRUE(r_cold.cache_stats.saved);

  // Locate the cached artifact key from disk.
  std::optional<svpp::cache::Blake3Digest> key_opt;
  for (const auto& entry :
       std::filesystem::recursive_directory_iterator(cache_dir.Path() / "derived_exec")) {
    if (!entry.is_regular_file()) continue;
    auto parsed = svpp::cache::Blake3Digest::FromHex(entry.path().stem().string());
    ASSERT_TRUE(parsed.has_value()) << entry.path().string();
    key_opt = *parsed;
  }
  ASSERT_TRUE(key_opt.has_value());
  const auto clean_loaded = cas.LoadDerivedExecArtifact(*key_opt);
  ASSERT_TRUE(clean_loaded.has_value() && clean_loaded->has_value());

  const std::vector<CraftedMutationKind> cases = {
      CraftedMutationKind::kMaxCombLevelOverflow,
      CraftedMutationKind::kWideConstSliceZeroWriteWidth,
      CraftedMutationKind::kWideDynSliceNegClipLo,
      CraftedMutationKind::kBackwardCondJump,
      CraftedMutationKind::kInvalidBinarySubop,
      CraftedMutationKind::kWideBindingWidthMismatch,
      CraftedMutationKind::kProgramReservedFlags,
      CraftedMutationKind::kSvaReservedFlags,
  };
  for (const CraftedMutationKind kind : cases) {
    bool mutated = false;
    const std::vector<uint8_t> crafted =
        RebuildMutatedDerivedExec((*clean_loaded)->Root(), kind, mutated);
    ASSERT_TRUE(mutated) << "mutation case " << static_cast<int>(kind) << " did not apply";
    // Overwrite cache entry with a structurally valid, BLAKE3-signed crafted FlatBuffer.
    ASSERT_TRUE(cas.PutDerivedExecArtifact(*key_opt, crafted).has_value());

    const CapturedRun r_fallback = ExecuteWithOptions(*comp, opts);
    EXPECT_TRUE(r_fallback.cache_stats.enabled) << "case=" << static_cast<int>(kind);
    EXPECT_FALSE(r_fallback.cache_stats.hit) << "case=" << static_cast<int>(kind);
    EXPECT_TRUE(r_fallback.cache_stats.saved) << "case=" << static_cast<int>(kind);
    ExpectBitExactParity(r_cold, r_fallback);
  }

  // Subsequent run hits the healed artifact.
  const CapturedRun r_warm = ExecuteWithOptions(*comp, opts);
  EXPECT_TRUE(r_warm.cache_stats.hit);
  ExpectBitExactParity(r_cold, r_warm);
}

}  // namespace
