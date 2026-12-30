/// @file svpp_real_ip_uvm_gate_test.cpp
/// @brief Self-contained in-repo production-grade RTL IP benchmarks & UVM package-class
/// regression suite for IEEE Track 3 (validates real-IP patterns even without external corpus):
///   1. Full RV32I+B ALU IP (`pkg` enums/structs, unpacked array `localparam`, `always_comb`
///      self-update & unpacked-array Brent-Kung popcount, dynamic `[i*2 +: 2]` LHS slices)
///   2. Parameterized AXI-Lite / Fall-Through FIFO Bridge IP (`pkg` constant functions, 2D packed
///      array memory inside nested `generate`, LZC tree, unconnected `.port()` outputs)
///   3. Package-scoped parameters, nested `'{...}` constant patterns, and package-declared OOP
///      class methods resolving enclosing package constants (`uvm-1.2` `uvm_pkg` pattern).

#include <gtest/gtest.h>

#include <array>
#include <bit>
#include <cstdint>
#include <cstdio>
#include <string>
#include <string_view>

#include "svpp/frontend/lower.hpp"
#include "svpp/sim/kernel.hpp"

namespace {

std::string RunBothBackendsAndAssertMatch(std::string_view sv_src, std::string_view top_name) {
  svpp::frontend::CompileOptions copts;
  copts.top_module = std::string(top_name);
  auto compiled =
      svpp::frontend::CompileString(std::string(top_name) + ".sv", std::string(sv_src), copts);
  if (!compiled.has_value()) {
    ADD_FAILURE() << "CompileString failed: " << compiled.error().message;
    return {};
  }

  svpp::sim::RunOptions scalar_opts;
  scalar_opts.backend = svpp::sim::BackendKind::kCpuScalar;
  scalar_opts.max_time = 100000;
  svpp::sim::Kernel k_scalar(*compiled, scalar_opts);
  auto r_scalar = k_scalar.Run();
  if (!r_scalar.has_value()) {
    ADD_FAILURE() << "Scalar sim failed: " << r_scalar.error().message;
    return {};
  }

  svpp::sim::RunOptions par_opts;
  par_opts.backend = svpp::sim::BackendKind::kCpuParallel;
  par_opts.threads = 4;
  par_opts.max_time = 100000;
  svpp::sim::Kernel k_par(*compiled, par_opts);
  auto r_par = k_par.Run();
  if (!r_par.has_value()) {
    ADD_FAILURE() << "Parallel sim failed: " << r_par.error().message;
    return {};
  }

  EXPECT_EQ(r_scalar->stdout_text, r_par->stdout_text)
      << "Scalar vs Parallel (--threads 4) transcript mismatch!";
  return r_scalar->stdout_text;
}

// =============================================================================
// 1. In-Repo Production RTL IP Benchmark #1: RV32I + Bitmanip ALU
// =============================================================================

TEST(SvppRealIpUvmGateTest, Rv32iBitmanipAluIpGoldenParity) {
  constexpr std::string_view kSv = R"sv(
    package rv_alu_pkg;
      typedef enum logic [3:0] {
        OP_ADD  = 4'd0,
        OP_SUB  = 4'd1,
        OP_SLL  = 4'd2,
        OP_SRL  = 4'd3,
        OP_SRA  = 4'd4,
        OP_SLT  = 4'd5,
        OP_SLTU = 4'd6,
        OP_XOR  = 4'd7,
        OP_CPOP = 4'd8,
        OP_SH2  = 4'd9,
        OP_MASK = 4'd10
      } alu_op_e;

      typedef struct packed {
        logic [3:0]  tag;
        logic [31:0] mask;
      } alu_cfg_t;

      localparam alu_cfg_t DefaultCfg = '{tag: 4'hA, mask: 32'h0F0F_0F0F};
      localparam logic [31:0] StageMasks [4] = '{
        32'h5555_5555, 32'h3333_3333, 32'h0F0F_0F0F, 32'h00FF_00FF
      };
    endpackage

    module rv32_alu_ip import rv_alu_pkg::*; (
      input  alu_op_e     op_i,
      input  logic [31:0] a_i,
      input  logic [31:0] b_i,
      output logic [31:0] res_o,
      output logic [7:0]  vld_o
    );
      // Unpacked array written & read inside the same `always_comb` (IEEE §9.2.2.2.1(b)).
      logic [5:0] pcnt [32];
      always_comb begin
        pcnt = '{default: 6'd0};
        for (int unsigned i = 1; i < 32; i += 2) begin
          pcnt[i] = {5'd0, a_i[i]} + {5'd0, a_i[i - 1]};
        end
        for (int unsigned i = 3; i < 32; i += 4) begin
          pcnt[i] = pcnt[i - 2] + pcnt[i];
        end
        for (int unsigned i = 7; i < 32; i += 8) begin
          pcnt[i] = pcnt[i - 4] + pcnt[i];
        end
        for (int unsigned i = 15; i < 32; i += 16) begin
          pcnt[i] = pcnt[i - 8] + pcnt[i];
        end
        pcnt[31] = pcnt[15] + pcnt[31];
      end

      // Self-updated signal + dynamic indexed part-select lvalue (`vld_o[k*2 +: 2]`).
      logic [31:0] masked_acc;
      always_comb begin
        masked_acc = a_i;
        masked_acc = (masked_acc & StageMasks[0]) ^ (b_i & StageMasks[1]);
        masked_acc = (masked_acc | (DefaultCfg.mask & StageMasks[2])) ^ StageMasks[3];
        for (int k = 0; k < 4; k = k + 1) begin
          vld_o[k*2 +: 2] = {2{b_i[k]}};
        end
      end

      always_comb begin
        unique case (op_i)
          OP_ADD:  res_o = a_i + b_i;
          OP_SUB:  res_o = a_i - b_i;
          OP_SLL:  res_o = a_i << b_i[4:0];
          OP_SRL:  res_o = a_i >> b_i[4:0];
          OP_SRA:  res_o = $unsigned($signed(a_i) >>> b_i[4:0]);
          OP_SLT:  res_o = ($signed(a_i) < $signed(b_i)) ? 32'd1 : 32'd0;
          OP_SLTU: res_o = (a_i < b_i) ? 32'd1 : 32'd0;
          OP_XOR:  res_o = a_i ^ b_i;
          OP_CPOP: res_o = {26'd0, pcnt[31]};
          OP_SH2:  res_o = (a_i << 2) + b_i;
          OP_MASK: res_o = masked_acc;
          default: res_o = 32'd0;
        endcase
      end
    endmodule

    module tb_rv32_alu_ip;
      import rv_alu_pkg::*;
      alu_op_e op;
      logic [31:0] a, b, res;
      logic [7:0]  vld;

      rv32_alu_ip u_dut(.op_i(op), .a_i(a), .b_i(b), .res_o(res), .vld_o(vld));

      task automatic check_op(input alu_op_e o, input logic [31:0] av, input logic [31:0] bv);
        begin
          op = o; a = av; b = bv;
          #1;
          $display("OP=%0d RES=%08x VLD=%02x", o, res, vld);
        end
      endtask

      initial begin
        check_op(OP_ADD,  32'h8000_0005, 32'h7FFF_FFF3);
        check_op(OP_SUB,  32'h8000_0005, 32'h7FFF_FFF3);
        check_op(OP_SLL,  32'hA55A_C33C, 32'd7);
        check_op(OP_SRL,  32'hA55A_C33C, 32'd7);
        check_op(OP_SRA,  32'hA55A_C33C, 32'd7);
        check_op(OP_SLT,  32'h8000_0005, 32'h0000_0001);
        check_op(OP_SLTU, 32'h8000_0005, 32'h0000_0001);
        check_op(OP_XOR,  32'hA55A_C33C, 32'h5AA5_3CC3);
        check_op(OP_CPOP, 32'hA55A_C33C, 32'h0000_000A);
        check_op(OP_SH2,  32'h0000_1234, 32'h0000_0005);
        check_op(OP_MASK, 32'hA55A_C33C, 32'h1234_5678);
        $finish;
      end
    endmodule
  )sv";

  const std::string out = RunBothBackendsAndAssertMatch(kSv, "tb_rv32_alu_ip");
  EXPECT_NE(out.find("OP=0 RES=fffffff8 VLD=0f"), std::string::npos);
  EXPECT_NE(out.find("OP=1 RES=00000012 VLD=0f"), std::string::npos);
  EXPECT_NE(out.find("OP=2 RES=ad619e00 VLD=3f"), std::string::npos);
  EXPECT_NE(out.find("OP=3 RES=014ab586 VLD=3f"), std::string::npos);
  EXPECT_NE(out.find("OP=4 RES=ff4ab586 VLD=3f"), std::string::npos);
  EXPECT_NE(out.find("OP=5 RES=00000001 VLD=03"), std::string::npos);
  EXPECT_NE(out.find("OP=6 RES=00000000 VLD=03"), std::string::npos);
  EXPECT_NE(out.find("OP=7 RES=ffffffff VLD=0f"), std::string::npos);
  const auto expected_pop = static_cast<uint32_t>(std::popcount(0xA55AC33Cu));
  EXPECT_EQ(expected_pop, 16u);
  EXPECT_NE(out.find("OP=8 RES=00000010 VLD=cc"), std::string::npos);
  EXPECT_NE(out.find("OP=9 RES=000048d5 VLD=33"), std::string::npos);
  const uint32_t m_acc =
      (((0xA55AC33Cu & 0x55555555u) ^ (0x12345678u & 0x33333333u)) | (0x0F0F0F0Fu & 0x0F0F0F0Fu)) ^
      0x00FF00FFu;
  std::array<char, 64> expected_mask{};
  std::snprintf(expected_mask.data(), expected_mask.size(), "OP=10 RES=%08x VLD=c0", m_acc);
  EXPECT_NE(out.find(expected_mask.data()), std::string::npos) << out;
}

// =============================================================================
// 2. In-Repo Production RTL IP Benchmark #2: AXI-Lite / Fall-Through FIFO Bridge
// =============================================================================

TEST(SvppRealIpUvmGateTest, AxiLiteFifoBridgeWithConstFuncAnd2dPackedGenTree) {
  constexpr std::string_view kSv = R"sv(
    package bridge_pkg;
      function automatic int unsigned idx_width(input int unsigned n);
        if (n > 32'd1) begin
          return unsigned'($clog2(n));
        end else begin
          return 32'd1;
        end
      endfunction

      function automatic int unsigned cnt_width(input int unsigned n);
        return idx_width(n + 1);
      endfunction

      typedef struct packed {
        logic [3:0]  addr;
        logic [15:0] data;
      } axi_pkt_t;

      localparam axi_pkt_t [1:0] SeedPkts = '{
        '{addr: 4'h2, data: 16'hBEEF},
        '{addr: 4'h1, data: 16'hCAFE}
      };
    endpackage

    module sync_fifo_ip import bridge_pkg::*; #(
      parameter bit          FallThrough = 1'b1,
      parameter int unsigned Depth       = 6,
      parameter type         data_t      = axi_pkt_t,
      localparam int unsigned PtrW       = bridge_pkg::idx_width(Depth),
      localparam int unsigned CntW       = bridge_pkg::cnt_width(Depth)
    ) (
      input  logic            clk_i,
      input  logic            rst_ni,
      input  logic            push_i,
      input  data_t           data_i,
      output logic            full_o,
      input  logic            pop_i,
      output data_t           data_o,
      output logic            empty_o,
      output logic [CntW-1:0] usage_o
    );
      if (Depth > 0) begin : gen_fifo
        logic [PtrW-1:0] rd_q, rd_n, wr_q, wr_n;
        logic [CntW-1:0] cnt_q, cnt_n;
        data_t [Depth-1:0] mem_q, mem_n;

        assign usage_o = cnt_q;
        assign full_o  = (cnt_q == Depth[CntW-1:0]);
        assign empty_o = (cnt_q == '0) & ~(FallThrough & push_i);

        always_comb begin
          rd_n   = rd_q;
          wr_n   = wr_q;
          cnt_n  = cnt_q;
          mem_n  = mem_q;
          data_o = mem_q[rd_q];

          if (push_i && !full_o) begin
            mem_n[wr_q] = data_i;
            wr_n        = (wr_q == Depth[PtrW-1:0] - 1) ? '0 : (wr_q + 1'b1);
            cnt_n       = cnt_q + 1'b1;
          end
          if (pop_i && !empty_o) begin
            rd_n  = (rd_q == Depth[PtrW-1:0] - 1) ? '0 : (rd_q + 1'b1);
            cnt_n = cnt_q - 1'b1;
          end
          if (push_i && pop_i && !full_o && !empty_o) begin
            cnt_n = cnt_q;
          end
          if (FallThrough && (cnt_q == '0) && push_i) begin
            data_o = data_i;
            if (pop_i) begin
              cnt_n = cnt_q;
              rd_n  = rd_q;
              wr_n  = wr_q;
            end
          end
        end

        always_ff @(posedge clk_i or negedge rst_ni) begin
          if (!rst_ni) begin
            rd_q  <= '0;
            wr_q  <= '0;
            cnt_q <= '0;
            mem_q <= '0;
          end else begin
            rd_q  <= rd_n;
            wr_q  <= wr_n;
            cnt_q <= cnt_n;
            mem_q <= mem_n;
          end
        end
      end
    endmodule

    module axi_lite_bridge_ip import bridge_pkg::*; (
      input  logic        clk_i,
      input  logic        rst_ni,
      input  logic        aw_valid_i,
      input  logic [3:0]  aw_addr_i,
      input  logic [15:0] w_data_i,
      output logic        aw_ready_o,
      input  logic        r_ready_i,
      output logic        r_valid_o,
      output logic [3:0]  r_addr_o,
      output logic [15:0] r_data_o
    );
      axi_pkt_t in_pkt, out_pkt;
      logic fifo_full, fifo_empty;
      assign in_pkt     = '{addr: aw_addr_i, data: w_data_i};
      assign aw_ready_o = !fifo_full;
      assign r_valid_o  = !fifo_empty;
      assign r_addr_o   = out_pkt.addr;
      assign r_data_o   = out_pkt.data;

      sync_fifo_ip #(.FallThrough(1'b1), .Depth(6)) u_fifo (
        .clk_i(clk_i),
        .rst_ni(rst_ni),
        .push_i(aw_valid_i && aw_ready_o),
        .data_i(in_pkt),
        .full_o(fifo_full),
        .pop_i(r_valid_o && r_ready_i),
        .data_o(out_pkt),
        .empty_o(fifo_empty),
        .usage_o( /* intentionally unconnected */ )
      );
    endmodule

    module tb_axi_bridge;
      import bridge_pkg::*;
      logic clk, rst_n, aw_v, aw_r, r_r, r_v;
      logic [3:0]  aw_a, r_a;
      logic [15:0] w_d, r_d;

      axi_lite_bridge_ip u_br (
        .clk_i(clk), .rst_ni(rst_n),
        .aw_valid_i(aw_v), .aw_addr_i(aw_a), .w_data_i(w_d), .aw_ready_o(aw_r),
        .r_ready_i(r_r), .r_valid_o(r_v), .r_addr_o(r_a), .r_data_o(r_d)
      );

      task automatic cyc(input logic av, input logic [3:0] aa, input logic [15:0] wd,
                         input logic rr);
        begin
          aw_v = av; aw_a = aa; w_d = wd; r_r = rr;
          #1;
          $display("BR rv=%0d ra=%x rd=%04x awr=%0d", r_v, r_a, r_d, aw_r);
          clk = 1'b1; #2; clk = 1'b0; #1;
        end
      endtask

      initial begin
        clk = 0; rst_n = 0; aw_v = 0; aw_a = 0; w_d = 0; r_r = 0;
        #2; rst_n = 1; #2;
        // 1. Fall-through single-cycle bypass
        cyc(1, 4'hA, 16'h1122, 1);
        // 2. Push 4 items without draining
        cyc(1, 4'h1, 16'hAA01, 0);
        cyc(1, 4'h2, 16'hAA02, 0);
        cyc(1, 4'h3, 16'hAA03, 0);
        cyc(1, 4'h4, 16'hAA04, 0);
        // 3. Simultaneous push + pop
        cyc(1, 4'h5, 16'hAA05, 1);
        // 4. Drain remaining 4 items
        cyc(0, 4'h0, 16'h0000, 1);
        cyc(0, 4'h0, 16'h0000, 1);
        cyc(0, 4'h0, 16'h0000, 1);
        cyc(0, 4'h0, 16'h0000, 1);
        // 5. Empty check + verify SeedPkts constant packed array
        cyc(0, 4'h0, 16'h0000, 0);
        $display("SEEDS=%05x_%05x", SeedPkts[1], SeedPkts[0]);
        $finish;
      end
    endmodule
  )sv";

  const std::string out = RunBothBackendsAndAssertMatch(kSv, "tb_axi_bridge");
  EXPECT_NE(out.find("BR rv=1 ra=a rd=1122 awr=1"), std::string::npos) << out;
  EXPECT_NE(out.find("BR rv=1 ra=1 rd=aa01 awr=1"), std::string::npos) << out;
  EXPECT_NE(out.find("BR rv=1 ra=2 rd=aa02 awr=1"), std::string::npos) << out;
  EXPECT_NE(out.find("BR rv=1 ra=3 rd=aa03 awr=1"), std::string::npos) << out;
  EXPECT_NE(out.find("BR rv=1 ra=4 rd=aa04 awr=1"), std::string::npos) << out;
  EXPECT_NE(out.find("BR rv=1 ra=5 rd=aa05 awr=1"), std::string::npos) << out;
  EXPECT_NE(out.find("BR rv=0 ra=0 rd=0000 awr=1"), std::string::npos) << out;
  EXPECT_NE(out.find("SEEDS=2beef_1cafe"), std::string::npos) << out;
}

// =============================================================================
// 3. Package-Declared OOP Classes Resolving Enclosing Package Constants (UVM 1.2 Pattern)
// =============================================================================

TEST(SvppRealIpUvmGateTest, PackageClassMethodsSeePackageParamsAndEnums) {
  constexpr std::string_view kSv = R"sv(
    package mini_uvm_pkg;
      parameter int UVM_COPY    = 1;
      parameter int UVM_COMPARE = 2;
      parameter int UVM_PRINT   = 3;

      typedef enum int {
        UVM_NONE = 0,
        UVM_LOW  = 100,
        UVM_HIGH = 300
      } uvm_verbosity;

      class uvm_policy_like;
        string name_m;
        function new(string n = "pol");
          name_m = n;
        endfunction
        function string get_fn_type(int what);
          case (what)
            UVM_COPY:    return "copy";
            UVM_COMPARE: return "compare";
            UVM_PRINT:   return "print";
            default:     return "unknown";
          endcase
        endfunction
        function int default_verb();
          return UVM_LOW;
        endfunction
      endclass
    endpackage

    module tb_pkg_class;
      import mini_uvm_pkg::*;
      initial begin
        automatic uvm_policy_like p = new("p0");
        $display("FN=%s,%s,%s VERB=%0d SCOPED=%0d",
                 p.get_fn_type(mini_uvm_pkg::UVM_COPY),
                 p.get_fn_type(UVM_COMPARE),
                 p.get_fn_type(99),
                 p.default_verb(),
                 mini_uvm_pkg::UVM_HIGH);
        $finish;
      end
    endmodule
  )sv";

  const std::string out = RunBothBackendsAndAssertMatch(kSv, "tb_pkg_class");
  EXPECT_NE(out.find("FN=copy,compare,unknown VERB=100 SCOPED=300"), std::string::npos) << out;
}

TEST(SvppRealIpUvmGateTest, PackageGlobalVarsAndOmittedCallArgsAsanSafe) {
  constexpr std::string_view kSv = R"sv(
    package glob_pkg;
      int g_counter = 0;

      class worker_c;
        function int add3(int a, int b = 10, int c = 20);
          g_counter = g_counter + a + b + c;
          return g_counter;
        endfunction
      endclass
    endpackage

    module tb_pkg_glob;
      import glob_pkg::*;
      initial begin
        automatic worker_c w = new();
        int r1, r2;
        r1 = w.add3(1, , 3);
        r2 = w.add3(5, 6, 7);
        $display("GLOB r1=%0d r2=%0d g=%0d t=%0t", r1, r2, g_counter, $realtime);
        $finish;
      end
    endmodule
  )sv";

  const std::string out = RunBothBackendsAndAssertMatch(kSv, "tb_pkg_glob");
  // IEEE 1800-2023 §13.5.3: omitted middle positional arg uses formal default `b = 10`:
  // r1 = 1 + 10 + 3 = 14; r2 = 14 + 5 + 6 + 7 = 32.
  EXPECT_NE(out.find("GLOB r1=14 r2=32 g=32"), std::string::npos) << out;
}

TEST(SvppRealIpUvmGateTest, OpenTitanIbexCoreElabAndHierRefPatterns) {
  constexpr std::string_view kSv = R"sv(
    package ot_cfg_pkg;
      typedef struct packed {
        logic       en;
        logic [6:0] val;
      } cfg_t;
      parameter cfg_t DefaultArr[2] = '{
        '{en: 1'b1, val: 7'd15},
        '{en: 1'b0, val: 7'd33}
      };
      localparam int W = 8;
      function automatic logic [W-1:0] double_low(logic [15:0] x);
        return x[W-1:0] << 1;
      endfunction
    endpackage

    module ot_leaf #(
      parameter ot_cfg_pkg::cfg_t CfgArr[2] = ot_cfg_pkg::DefaultArr,
      parameter int UseDsp = "no"
    ) (
      input  logic       clk_i,
      output logic [7:0] out_o,
      output logic       hier_ok_o
    );
      logic [7:0] inner_q;
      if (UseDsp == "yes") begin : g_dsp
        assign out_o = 8'hFF;
      end else begin : g_std
        assign out_o = {CfgArr[0].en, CfgArr[0].val};
      end

      // Upward IEEE §23.8 hierarchical reference to parent module signal.
      assign hier_ok_o = ot_core.hart_flag_i;

      always_ff @(posedge clk_i) begin
        inner_q <= out_o;
      end
    endmodule

    module ot_core import ot_cfg_pkg::*; #(
      parameter cfg_t CoreCfg[2] = ot_cfg_pkg::DefaultArr
    ) (
      input  logic       clk_i,
      input  logic       hart_flag_i,
      output logic [7:0] res_o,
      output logic       hier_o
    );
      logic [7:0] src_arr [2];
      assign src_arr[0] = 8'hA5;
      assign src_arr[1] = 8'h5A;

      if (1) begin : g_sub
        logic [7:0] unused_arr [2];
        assign unused_arr = src_arr;
        ot_leaf #(.CfgArr(CoreCfg), .UseDsp("no")) u_leaf (
          .clk_i(clk_i),
          .out_o(res_o),
          .hier_ok_o(hier_o)
        );
      end

      // Downward generate-prefixed hierarchical signal reference.
      logic [7:0] peek_leaf;
      assign peek_leaf = g_sub.u_leaf.out_o;
    endmodule

    module tb_ot_patterns;
      logic clk = 1'b0;
      logic [7:0] res;
      logic hier;
      ot_core u_core(.clk_i(clk), .hart_flag_i(1'b1), .res_o(res), .hier_o(hier));
      initial begin
        #1 clk = 1'b1;
        #1;
        $display("OT res=%02x hier=%0d fn=%02x",
                 res, hier, ot_cfg_pkg::double_low(16'h0015));
        $finish;
      end
    endmodule
  )sv";

  const std::string out = RunBothBackendsAndAssertMatch(kSv, "tb_ot_patterns");
  EXPECT_NE(out.find("OT res=8f hier=1 fn=2a"), std::string::npos) << out;
}

TEST(SvppRealIpUvmGateTest, UpstreamUvm12ParameterizedClassAndPureVirtualPatterns) {
  constexpr std::string_view kSv = R"sv(
    package uvm_pat_pkg;
      virtual class base_obj;
        pure virtual function int score();
        function int doubled_score();
          return score() * 2;
        endfunction
      endclass

      class res_types;
        typedef enum bit [1:0] {
          TYPE_OVERRIDE = 2'b01,
          NAME_OVERRIDE = 2'b10
        } override_e;
      endclass

      class cfg_db #(type T = int);
        static function int get_tag(int x);
          return x + 7;
        endfunction
      endclass

      typedef cfg_db #(base_obj) cfg_obj_misc;

      class reg_t #(type T = base_obj, string Tname = "base");
        static function T make_one();
          T o;
          o = new();
          return o;
        endfunction
      endclass

      class util_t #(type TYPE = int);
        static function string label();
          return TYPE::type_name;
        endfunction
      endclass

      class concrete_obj extends base_obj;
        typedef reg_t #(concrete_obj, "concrete_obj") type_id;
        virtual function int score();
          return 21;
        endfunction
      endclass
    endpackage

    module tb_uvm_pat;
      import uvm_pat_pkg::*;
      initial begin
        automatic concrete_obj c = concrete_obj::type_id::make_one();
        automatic int t = cfg_obj_misc::get_tag(5);
        automatic int ov = res_types::TYPE_OVERRIDE | res_types::NAME_OVERRIDE;
        $display("UVM_PAT score=%0d tag=%0d ov=%0d", c.doubled_score(), t, ov);
        $finish;
      end
    endmodule
  )sv";

  const std::string out = RunBothBackendsAndAssertMatch(kSv, "tb_uvm_pat");
  EXPECT_NE(out.find("UVM_PAT score=42 tag=12 ov=3"), std::string::npos) << out;
}

}  // namespace
