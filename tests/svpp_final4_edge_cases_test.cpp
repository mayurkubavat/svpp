// =============================================================================
// svpp_final4_edge_cases_test.cpp — End-to-End Regressions for Final 4 UVM/CRV
// Edge Cases:
//   1. Unpacked array `localparam` concatenation `{e0, ..., SUB}` & replication
//      `{N{SUB}}` (class, package, module, unsized `[]`, nested `{E0, {2{SUB}}}`).
//   2. Inline `req.randomize() with { foreach (req.arr[j]) { solve req.a before
//      req.arr[j].b; } }` + receiver-prefixed pure fn calls + §18.7 shadowing.
//   3. Nested `foreach (nd[i]) { foreach (nd[j]) { ... } }` over packed-struct
//      arrays (class & inline), receiver-prefixed arrays, and non-zero/descending
//      fixed object arrays (`nd[3:0]`, `nd[1:4]`, 2-D `nd[2][2]`).
//   4. Pure package function bit-select / slice LHS & RHS (`col[IDX] = a[IDX]`)
//      inlined into `randomize() with`: `package automatic`, non-zero LSB,
//      ascending vector, implicit return variable, dynamic bit & indexed part-
//      select, packed-struct member bit-select, 2-D packed, and wide `[199:0]`.
// =============================================================================

#include <gtest/gtest.h>

#include <string>
#include <string_view>

#include "svpp/frontend/lower.hpp"
#include "svpp/sim/kernel.hpp"
#ifdef SVPP_HAS_CRAVE
#include "svpp/crave/crave_solver.hpp"
#endif

namespace {

using namespace svpp;

std::string CollectDiags(const frontend::CompileResult& compiled) {
  std::string out;
  for (const auto& d : compiled.diagnostics.Diagnostics()) {
    out += d.message + "\n";
  }
  return out;
}

std::string RunSv(std::string_view sv, const char* filename, bool enable_crv = false) {
  frontend::CompileOptions copts;
  copts.features.enable_crv = enable_crv;
  auto compiled = frontend::CompileStringWithDiagnostics(filename, std::string(sv), copts);
  if (compiled.diagnostics.HasErrors()) {
    ADD_FAILURE() << "Compile failed for " << filename << ":\n" << CollectDiags(compiled);
    return {};
  }
  if (!compiled.design.has_value()) {
    ADD_FAILURE() << "Missing design for " << filename;
    return {};
  }
  sim::Kernel kernel(*compiled.design);
#ifdef SVPP_HAS_CRAVE
  std::unique_ptr<sim::ConstraintSolver> solver;
  if (enable_crv) {
    solver = crave_adapter::CreateCraveSolver();
    kernel.SetConstraintSolver(solver.get());
  }
#endif
  auto res = kernel.Run();
  if (!res.has_value()) {
    ADD_FAILURE() << "Sim failed for " << filename << ": " << res.error().message;
    return {};
  }
  return res->stdout_text;
}

// =============================================================================
// Edge Case 1: Unpacked Array `localparam` Concatenation & Replication
// =============================================================================

TEST(Final4EdgeCasesTest, EdgeCase1UnpackedArrayLocalparamConcatAndReplicate) {
  constexpr std::string_view kSv = R"(
package ec1_pkg;
  typedef enum logic [3:0] {
    E0 = 4'h1,
    E1 = 4'h2,
    E2 = 4'h3,
    E3 = 4'h4
  } op_t;

  localparam op_t PSUB[2] = '{E0, E1};
  localparam op_t PALL[4] = {E2, E3, PSUB};

  class Holder;
    localparam op_t SUB[2] = '{E0, E1};
    localparam op_t ALL[4] = {E2, E3, SUB};
    localparam op_t REP[4] = {2{SUB}};
    localparam op_t NEST[5] = {E3, {2{SUB}}};
    localparam op_t UNSIZED[] = {E2, SUB};

    function void check();
      op_t q_all[$] = ALL;
      op_t q_rep[$] = REP;
      op_t q_nest[$] = NEST;
      op_t q_uns[$] = UNSIZED;
      op_t fixed_arr[4];
      fixed_arr = ALL;
      $display("CLS all=%0d:%0d,%0d,%0d,%0d rep=%0d,%0d,%0d,%0d nest=%0d:%0d,%0d,%0d uns=%0d:%0d,%0d,%0d fix=%0d,%0d",
               q_all.size(), q_all[0], q_all[1], q_all[2], q_all[3],
               q_rep[0], q_rep[1], q_rep[2], q_rep[3],
               q_nest.size(), q_nest[0], q_nest[1], q_nest[4],
               q_uns.size(), q_uns[0], q_uns[1], q_uns[2],
               fixed_arr[0], fixed_arr[3]);
    endfunction
  endclass
endpackage

module top;
  import ec1_pkg::*;

  localparam op_t MSUB[2] = '{E0, E1};
  localparam op_t MALL[4] = {E2, E3, MSUB};
  localparam op_t MREP[4] = {2{MSUB}};
  localparam op_t MUNS[] = {E3, MSUB};

  initial begin
    automatic Holder h = new();
    automatic op_t mq[$] = MALL;
    automatic op_t mr[$] = MREP;
    automatic op_t mu[$] = MUNS;
    automatic op_t pq[$] = PALL;
    op_t marr[4];
    h.check();
    marr = MALL;
    $display("MOD mq=%0d:%0d,%0d,%0d,%0d mr=%0d,%0d,%0d,%0d mu=%0d:%0d,%0d,%0d pq=%0d,%0d marr=%0d,%0d",
             mq.size(), mq[0], mq[1], mq[2], mq[3],
             mr[0], mr[1], mr[2], mr[3],
             mu.size(), mu[0], mu[1], mu[2],
             pq[0], pq[3], marr[0], marr[3]);
  end
endmodule
)";
  const std::string out = RunSv(kSv, "ec1_concat_rep.sv");
  EXPECT_NE(out.find("CLS all=4:3,4,1,2 rep=1,2,1,2 nest=5:4,1,2 uns=3:3,1,2 fix=3,2"),
            std::string::npos)
      << out;
  EXPECT_NE(out.find("MOD mq=4:3,4,1,2 mr=1,2,1,2 mu=3:4,1,2 pq=3,2 marr=3,2"), std::string::npos)
      << out;
}

// =============================================================================
// Edge Case 2: Receiver-Prefixed `foreach`/`solve` & Pure Fn in `randomize() with`
// =============================================================================

TEST(Final4EdgeCasesTest, EdgeCase2InlineReceiverForeachSolveAndShadowing) {
  constexpr std::string_view kSv = R"(
package ec2_pkg;
  function automatic bit [7:0] double_plus1(bit [7:0] x);
    return (x << 1) + 8'd1;
  endfunction
endpackage

class Elem;
  rand bit [7:0] b;
endclass

class Req;
  rand bit [7:0] a;
  rand bit [7:0] col;
  rand Elem arr[3];
  function new();
    for (int i = 0; i < 3; i++) arr[i] = new();
  endfunction
endclass

class InnerBox;
  rand bit [7:0] x;
endclass

class ShadowTarget;
  rand InnerBox req;
  rand bit [7:0] x;
  function new();
    req = new();
  endfunction
endclass

module top;
  initial begin
    automatic Req req = new();
    automatic ShadowTarget st = new();
    automatic int ok1, ok2, ok_shadow;
    ok1 = req.randomize() with {
      req.a == 8'd10;
      req.col == ec2_pkg::double_plus1(req.a);
      foreach (req.arr[j]) {
        solve req.a before req.arr[j].b;
        req.arr[j].b == req.a + j[7:0];
      }
    };
    // IEEE 1800-2023 §18.7: `ShadowTarget` has its own field named `req`, so `req.x` MUST
    // resolve to target field `st.req.x`, NOT strip `req` as a receiver!
    begin
      automatic ShadowTarget req = new();
      ok_shadow = req.randomize() with {
        req.x == 8'd77;
        x == 8'd12;
      };
      ok2 = (req.req.x == 8'd77 && req.x == 8'd12);
    end
    $display("EC2 ok1=%0d a=%0d col=%0d b=%0d,%0d,%0d sh=%0d:%0d",
             ok1, req.a, req.col, req.arr[0].b, req.arr[1].b, req.arr[2].b, ok_shadow, ok2);
  end
endmodule
)";
  const std::string out = RunSv(kSv, "ec2_receiver_solve.sv", /*enable_crv=*/true);
  EXPECT_NE(out.find("EC2 ok1=1 a=10 col=21 b=10,11,12 sh=1:1"), std::string::npos) << out;
}

// =============================================================================
// Edge Case 3: Nested `foreach (nd[i]) { foreach (nd[j]) { ... } }`
// =============================================================================

TEST(Final4EdgeCasesTest, EdgeCase3NestedForeachPackedStructAndNonZeroObjArrays) {
  constexpr std::string_view kSv = R"(
typedef struct packed {
  bit [3:0] tag;
  bit [3:0] z;
} node_t;

class PackedGrid;
  rand node_t nd[4];
  constraint c_distinct {
    foreach (nd[i]) {
      nd[i].z inside {[4'd0:4'd3]};
      foreach (nd[j]) {
        (j >= i) || (nd[i].z != nd[j].z);
      }
    }
  }
endclass

class InlinePackedGrid;
  rand node_t nd[4];
endclass

class ObjNode;
  rand bit [3:0] z;
endclass

class DescObjGrid;
  rand ObjNode nd[3:0];
  rand ObjNode off[1:4];
  rand ObjNode mat[2][2];

  function new();
    for (int i = 0; i < 4; i++) begin
      nd[i] = new();
      off[i + 1] = new();
    end
    for (int r = 0; r < 2; r++)
      for (int c = 0; c < 2; c++)
        mat[r][c] = new();
  endfunction

  constraint c_obj_distinct {
    foreach (nd[i]) {
      nd[i].z inside {[4'd0:4'd3]};
      foreach (nd[j]) {
        (j >= i) || (nd[i].z != nd[j].z);
      }
    }
    foreach (off[i]) {
      off[i].z == i[3:0] + 4'd1;
    }
    foreach (mat[r, c]) {
      mat[r][c].z == r[3:0] * 4'd2 + c[3:0];
    }
  }
endclass

module top;
  initial begin
    automatic PackedGrid pg = new();
    automatic InlinePackedGrid ipg = new();
    automatic DescObjGrid og = new();
    automatic int ok1, ok2, ok3;
    automatic int distinct1 = 1, distinct2 = 1, distinct3 = 1, off_ok = 1, mat_ok = 1;

    ok1 = pg.randomize();
    for (int i = 0; i < 4; i++)
      for (int j = 0; j < i; j++)
        if (pg.nd[i].z == pg.nd[j].z) distinct1 = 0;

    ok2 = ipg.randomize() with {
      foreach (ipg.nd[i]) {
        ipg.nd[i].z inside {[4'd0:4'd3]};
        foreach (ipg.nd[j]) {
          (j >= i) || (ipg.nd[i].z != ipg.nd[j].z);
        }
      }
    };
    for (int i = 0; i < 4; i++)
      for (int j = 0; j < i; j++)
        if (ipg.nd[i].z == ipg.nd[j].z) distinct2 = 0;

    ok3 = og.randomize();
    for (int i = 0; i < 4; i++)
      for (int j = 0; j < i; j++)
        if (og.nd[i].z == og.nd[j].z) distinct3 = 0;
    for (int i = 1; i <= 4; i++)
      if (og.off[i].z != i[3:0] + 4'd1) off_ok = 0;
    for (int r = 0; r < 2; r++)
      for (int c = 0; c < 2; c++)
        if (og.mat[r][c].z != r[3:0] * 4'd2 + c[3:0]) mat_ok = 0;

    $display("EC3 ok=%0d,%0d,%0d d=%0d,%0d,%0d off=%0d mat=%0d",
             ok1, ok2, ok3, distinct1, distinct2, distinct3, off_ok, mat_ok);
  end
endmodule
)";
  const std::string out = RunSv(kSv, "ec3_nested_foreach.sv", /*enable_crv=*/true);
  EXPECT_NE(out.find("EC3 ok=1,1,1 d=1,1,1 off=1 mat=1"), std::string::npos) << out;
}

// =============================================================================
// Edge Case 4: Pure Package Function Bit-Select / Slice LHS & RHS
// =============================================================================

TEST(Final4EdgeCasesTest, EdgeCase4PurePkgFuncBitSliceLhsRhsMatrix) {
  constexpr std::string_view kSv = R"(
package automatic ec4_auto_pkg;
  // 1. `package automatic` allows local var initializers without `function automatic`.
  function bit [7:0] auto_bit_copy(bit [7:0] a);
    bit [7:0] col = 8'h00;
    col[5] = a[5];
    col[2] = a[2];
    return col;
  endfunction

  // 2. Implicit return variable partial bit-select before any whole-var assignment.
  function bit [7:0] place_bits(bit [7:0] a);
    place_bits[6] = a[6];
    place_bits[1] = a[1];
  endfunction

  // 3. Non-zero LSB packed vector `bit [7:2]`.
  function bit [5:0] nonzero_lsb(bit [7:2] a);
    bit [7:2] col = 6'h00;
    col[7] = a[7];
    col[4:2] = a[4:2];
    return col;
  endfunction

  // 4. Ascending packed vector `bit [0:7]` + ascending slice `col[1:3]`.
  function bit [0:7] asc_slice(bit [0:7] a);
    bit [0:7] col = 8'h00;
    col[0] = a[0];
    col[1:3] = a[1:3];
    col[7] = a[7];
    return col;
  endfunction

    // 5. Dynamic/symbolic bit-select & dynamic indexed part-select `[idx +: 2]` / `[idx -: 2]`.
  function bit [7:0] dyn_bit_and_part(bit [7:0] a, bit [2:0] idx, bit [2:0] pidx);
    bit [7:0] col = 8'h00;
    col[idx] = a[idx];
    col[pidx +: 2] = a[pidx +: 2];
    col[7 -: 2] = a[7 -: 2];
    return col;
  endfunction

  // 6. Packed-struct member bit-select & slice (`col.v[IDX] = a.v[IDX]`).
  typedef struct packed {
    bit [3:0] hi;
    bit [3:0] v;
  } pair_t;

  function bit [7:0] struct_member_bit(pair_t a);
    pair_t col = 8'h00;
    col.hi[2] = a.hi[2];
    col.v[1:0] = a.v[1:0];
    return col;
  endfunction

  // 7. 2-D packed array element LHS & RHS (`bit [1:0][3:0] col; col[1] = a[1];`).
  function bit [7:0] packed_2d(bit [1:0][3:0] a);
    bit [1:0][3:0] col = 8'h00;
    col[1] = a[1];
    col[0][2] = a[0][2];
    return col;
  endfunction

  // 8. Wide packed vector `bit [199:0]` (> 128 bits!).
  function bit [199:0] wide_bit(bit [199:0] a);
    bit [199:0] col = 200'h0;
    col[150] = a[150];
    col[3] = a[3];
    return col;
  endfunction
endpackage

class Ec4Tx;
  rand bit [7:0] a;
  rand bit [2:0] idx;
  rand bit [2:0] pidx;
  rand bit [7:0] r_auto;
  rand bit [7:0] r_place;
  rand bit [5:0] r_nz;
  rand bit [0:7] r_asc;
  rand bit [7:0] r_dyn;
  rand bit [7:0] r_st;
  rand bit [7:0] r_2d;
  rand bit [199:0] wa;
  rand bit [199:0] r_wide;
endclass

module top;
  initial begin
    automatic Ec4Tx tx = new();
    int ok;
    // a = 8'b1110_0111 = 8'hE7:
    //   auto_bit_copy: bits 5,2 -> 8'b0010_0100 = 8'h24
    //   place_bits: bits 6,1 -> 8'b0100_0010 = 8'h42
    //   nonzero_lsb(a[5:0] = 6'b10_0111 = {bit7=1,6=0,5=0,4=1,3=1,2=1}):
    //     col[7]=1, col[4:2]=3'b111 -> 6'b10_0111 = 6'h27
    //   asc_slice(8'b1110_0111): bit0=1, bits1..3=3'b110, bit7=1 -> 8'b1110_0001 = 8'hE1
    //   dyn_bit_and_part(8'hE7, idx=5, pidx=2): bit5=1, bits[3:2]=2'b01, bits[7:6]=2'b11 -> 8'hE4
    //   struct_member_bit(8'hE7): hi=4'hE (bit2=1 -> 4'h4), v=4'h7 (bits[1:0]=3) -> 8'h43
    //   packed_2d(8'hE7): a[1]=4'hE, a[0]=4'h7 (bit2=1 -> 4'h4) -> 8'hE4
    //   wide_bit((1<<150)|(1<<3)): col[150]=1, col[3]=1 -> exact match!
    ok = tx.randomize() with {
      a == 8'hE7;
      idx == 3'd5;
      pidx == 3'd2;
      r_auto == ec4_auto_pkg::auto_bit_copy(a);
      r_place == ec4_auto_pkg::place_bits(a);
      r_nz == ec4_auto_pkg::nonzero_lsb(a[5:0]);
      r_asc == ec4_auto_pkg::asc_slice(a);
      r_dyn == ec4_auto_pkg::dyn_bit_and_part(a, idx, pidx);
      r_st == ec4_auto_pkg::struct_member_bit(a);
      r_2d == ec4_auto_pkg::packed_2d(a);
      wa == ((200'h1 << 150) | 200'h8);
      r_wide == ec4_auto_pkg::wide_bit(wa);
    };
    $display("EC4 ok=%0d auto=%0h place=%0h nz=%0h asc=%0h dyn=%0h st=%0h p2d=%0h w150=%0b w3=%0b w0=%0b",
             ok, tx.r_auto, tx.r_place, tx.r_nz, tx.r_asc, tx.r_dyn, tx.r_st, tx.r_2d,
             tx.r_wide[150], tx.r_wide[3], tx.r_wide[0]);
  end
endmodule
)";
  const std::string out = RunSv(kSv, "ec4_pure_func_bitslice.sv", /*enable_crv=*/true);
  EXPECT_NE(out.find("EC4 ok=1 auto=24 place=42 nz=27 asc=e1 dyn=e4 st=43 p2d=e4 w150=1 w3=1 w0=0"),
            std::string::npos)
      << out;
}

// =============================================================================
// Review Regressions: MUST-FIX #1-#4 + Extra Corner Coverage
// =============================================================================

TEST(Final4EdgeCasesTest, MustFix1ShadowingImportedArrayParams) {
  constexpr std::string_view kSv = R"(
package shadow_pkg;
  localparam int X[2] = '{10, 20};
  localparam int A[2] = '{77, 88};
endpackage

module top;
  import shadow_pkg::*;
  // Module-scope scalar `X` shadows imported array `shadow_pkg::X`!
  localparam int X = 42;
  localparam int Y[2] = {X, 99};

  class ClsShadow;
    localparam int X = 55;
    localparam int CY[2] = {X, 66};
    function void run_cls();
      int cq[$] = CY;
      $display("CSH cy=%0d:%0d,%0d", cq.size(), cq[0], cq[1]);
    endfunction
  endclass

  initial begin
    automatic ClsShadow cs = new();
    automatic int yq[$] = Y;
    // Local variable `A` shadows imported array `shadow_pkg::A`!
    automatic int A[2] = '{3, 4};
    int dst[2];
    dst = A;
    cs.run_cls();
    $display("MSH y=%0d:%0d,%0d dst=%0d,%0d", yq.size(), yq[0], yq[1], dst[0], dst[1]);
  end
endmodule
)";
  const std::string out = RunSv(kSv, "mf1_shadow_array_params.sv");
  EXPECT_NE(out.find("CSH cy=2:55,66"), std::string::npos) << out;
  EXPECT_NE(out.find("MSH y=2:42,99 dst=3,4"), std::string::npos) << out;

  // `$unit` scalar `X` shadowing wildcard-imported `shadow_pkg::X[2]`.
  constexpr std::string_view kUnitShadowSv = R"(
package unit_shadow_pkg;
  localparam int X[2] = '{10, 20};
endpackage

import unit_shadow_pkg::*;
localparam int X = 31;

module top;
  localparam int UY[2] = {X, 32};
  initial begin
    automatic int uq[$] = UY;
    $display("USH uy=%0d:%0d,%0d x=%0d", uq.size(), uq[0], uq[1], $unit::X);
  end
endmodule
)";
  const std::string uout = RunSv(kUnitShadowSv, "mf1_unit_shadow_array_params.sv");
  EXPECT_NE(uout.find("USH uy=2:31,32 x=31"), std::string::npos) << uout;
}

TEST(Final4EdgeCasesTest, MustFix2UnpackedStructArrayNotMisSliced) {
  constexpr std::string_view kSv = R"(
typedef struct {
  string label;
  bit [3:0] z;
} u_t;

class UnpackedHolder;
  u_t uarr[2];
  rand bit [3:0] v;
  constraint c_bad { v == uarr[0].z; }
endclass

module top;
  initial begin
    automatic UnpackedHolder h = new();
    h.uarr[0].label = "abc";
    h.uarr[0].z = 4'd9;
    $display("MF2_OK %0d", h.randomize());
  end
endmodule
)";
  // Must NOT mis-slice an unpacked struct field as a packed bit-slice of `uarr[0]`.
  frontend::CompileOptions copts;
  copts.features.enable_crv = true;
  auto compiled =
      frontend::CompileStringWithDiagnostics("mf2_unpacked_struct.sv", std::string(kSv), copts);
  if (!compiled.diagnostics.HasErrors() && compiled.design.has_value()) {
    bool saw_uarr_slice = false;
    for (const auto& cc : compiled.design->constraint_classes) {
      for (const auto& blk : cc.constraints) {
        for (const auto& it : blk.items) {
          if (const auto* ei = std::get_if<ir::ConstraintExprItem>(&it.node); ei && ei->expr) {
            if (const auto* bin = std::get_if<ir::CBinaryExpr>(&ei->expr->node); bin && bin->rhs) {
              if (const auto* sl = std::get_if<ir::CSliceExpr>(&bin->rhs->node); sl && sl->base) {
                if (const auto* ai = std::get_if<ir::CArrayIndexExpr>(&sl->base->node);
                    ai && ai->array_name == "uarr") {
                  saw_uarr_slice = true;
                }
              }
            }
          }
        }
      }
    }
    EXPECT_FALSE(saw_uarr_slice);
  }
}

TEST(Final4EdgeCasesTest, MustFix3Sparse2dObjectArrayPreservesFlatIndex) {
  constexpr std::string_view kSv = R"(
class CellObj;
  rand bit [7:0] val;
endclass

class SparseGrid;
  rand CellObj mat[2][2];
  function new();
    // Leave row 0 completely null; allocate only `mat[1][0]` (flat index 2, NOT 0!).
    mat[0][0] = null;
    mat[0][1] = null;
    mat[1][0] = new();
    mat[1][1] = null;
  endfunction
  constraint c_sparse {
    mat[1][0].val == 8'hA7;
  }
endclass

module top;
  initial begin
    automatic SparseGrid g = new();
    int ok;
    ok = g.randomize();
    $display("MF3 ok=%0d val=%0h", ok, g.mat[1][0].val);
  end
endmodule
)";
  const std::string out = RunSv(kSv, "mf3_sparse_2d_obj.sv", /*enable_crv=*/true);
  EXPECT_NE(out.find("MF3 ok=1 val=a7"), std::string::npos) << out;
}

TEST(Final4EdgeCasesTest, MustFix4TwoDimPackedElementSliceAndExtraCorners) {
  constexpr std::string_view kSv = R"(
package automatic mf4_pkg;
  // 2-D packed with non-zero descending inner dim `[7:4]`.
  function bit [1:0] slice_2d_desc(bit [1:0][7:4] a);
    return a[1][7:6];
  endfunction

  // 2-D packed with ascending inner dim `[0:3]` + indexed part-select `[0 +: 2]`.
  function bit [1:0] slice_2d_asc(bit [1:0][0:3] a);
    return a[1][0 +: 2];
  endfunction

  // Dynamic `[idx +: 2]` and `[idx -: 2]` on ascending `bit [0:7]`.
  function bit [0:7] dyn_asc_parts(bit [0:7] a, bit [2:0] pi, bit [2:0] mi);
    bit [0:7] col = 8'h00;
    col[pi +: 2] = a[pi +: 2];
    col[mi -: 2] = a[mi -: 2];
    return col;
  endfunction
endpackage

class CornerItem;
  rand bit [7:0] x;
endclass

class Mf4Tx;
  rand bit [1:0][7:4] a_desc;
  rand bit [1:0][0:3] a_asc;
  rand bit [0:7] v_asc;
  rand bit [2:0] pi;
  rand bit [2:0] mi;
  rand bit [1:0] out_desc;
  rand bit [1:0] out_asc;
  rand bit [0:7] out_dyn_asc;
endclass

module top;
  initial begin
    automatic Mf4Tx tx = new();
    automatic CornerItem arr[2];
    automatic CornerItem req = new();
    automatic int ok1, ok2, ok3;
    arr[0] = new();
    arr[1] = new();
    req.x = 8'h3C;

    // a_desc = 8'hD5 -> a_desc[1] = 4'b1101 -> bits [7:6] = 2'b11 = 3.
    // a_asc  = 8'hA5 -> a_asc[1]  = 4'b1010 -> bits [0:1] = 2'b10 = 2.
    // v_asc  = 8'b1011_0110 (8'hB6), pi=1 ([1:2]=2'b01), mi=6 ([5:6]=2'b11) -> 8'b0010_0110 = 8'h26.
    ok1 = tx.randomize() with {
      a_desc == 8'hD5;
      a_asc == 8'hA5;
      v_asc == 8'hB6;
      pi == 3'd1;
      mi == 3'd6;
      out_desc == mf4_pkg::slice_2d_desc(a_desc);
      out_asc == mf4_pkg::slice_2d_asc(a_asc);
      out_dyn_asc == mf4_pkg::dyn_asc_parts(v_asc, pi, mi);
    };

    // Chained indexed receiver `arr[0].randomize() with { arr[0].x == 8'd5; }`
    // + `local::req.x` (must read caller's `req.x` = 8'h3C without stripping!).
    ok2 = arr[0].randomize() with { arr[0].x == 8'd5; };
    ok3 = arr[1].randomize() with { x == local::req.x; };

    $display("MF4 ok=%0d,%0d,%0d d=%0d a=%0d da=%0h a0=%0d a1=%0h",
             ok1, ok2, ok3, tx.out_desc, tx.out_asc, tx.out_dyn_asc, arr[0].x, arr[1].x);
  end
endmodule
)";
  const std::string out = RunSv(kSv, "mf4_2d_slice_and_corners.sv", /*enable_crv=*/true);
  EXPECT_NE(out.find("MF4 ok=1,1,1 d=3 a=2 da=26 a0=5 a1=3c"), std::string::npos) << out;

  // Verify explicit `static` local inside `package automatic` is rejected by pure CRV inliner.
  constexpr std::string_view kStaticLocalInAutoPkgSv = R"(
package automatic st_auto_pkg;
  function bit [7:0] bad_static(bit [7:0] a);
    static bit [7:0] acc = 8'h00;
    acc = acc + a;
    return acc;
  endfunction
endpackage

class StTx;
  rand bit [7:0] a;
  rand bit [7:0] y;
endclass

module top;
  initial begin
    automatic StTx t = new();
    int ok;
    ok = t.randomize() with {
      a == 8'h5;
      y == st_auto_pkg::bad_static(a);
    };
    $display("ST ok=%0d y=%0h", ok, t.y);
  end
endmodule
)";
  {
    frontend::CompileOptions copts;
    copts.features.enable_crv = true;
    auto compiled = frontend::CompileStringWithDiagnostics(
        "mf4_static_in_auto_pkg.sv", std::string(kStaticLocalInAutoPkgSv), copts);
    EXPECT_TRUE(compiled.diagnostics.HasErrors());
  }
}

}  // namespace
