#include <gtest/gtest.h>

#include <string>

#include "svpp/frontend/lower.hpp"
#include "svpp/sim/kernel.hpp"

namespace {

svpp::Result<svpp::sim::RunResult> CompileAndRun(const std::string& src,
                                                 svpp::sim::RunOptions opts = {}) {
  auto design = svpp::frontend::CompileString("types_expr_ieee_test.sv", src);
  if (!design.has_value()) {
    return std::unexpected(design.error());
  }
  svpp::sim::Kernel kernel(*design, std::move(opts));
  return kernel.Run();
}

// =============================================================================
// 1. IEEE 1800-2023 §7.3 Packed & Tagged Unions
// =============================================================================

TEST(SvppTypesExprIeeeTest, PackedUnionAliasingSlicingAndNesting) {
  constexpr const char* kSrc = R"sv(
    typedef struct packed {
      logic [15:0] hi;
      logic [15:0] lo;
    } half_s;

    typedef union packed {
      logic [31:0] word;
      half_s half;
      logic [3:0][7:0] bytes;
    } word_u;

    typedef struct packed {
      logic [7:0] tag;
      word_u payload;
    } packet_t;

    module top;
      word_u u;
      packet_t pkt;
      initial begin
        u.word = 32'hAABB_CCDD;
        $display("hi=%h lo=%h b0=%h b3=%h slice=%h",
                 u.half.hi, u.half.lo, u.bytes[0], u.bytes[3], u[15:8]);
        u.half.lo = 16'h1234;
        $display("after_lo=%h", u.word);
        u.bytes[2] = 8'hEE;
        $display("after_b2=%h", u.word);
        pkt.tag = 8'h5A;
        pkt.payload.word = 32'hDEADBEEF;
        $display("pkt=%h tag=%h hi=%h", pkt, pkt.tag, pkt.payload.half.hi);
        $finish;
      end
    endmodule
  )sv";

  const auto res = CompileAndRun(kSrc);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text,
            "hi=aabb lo=ccdd b0=dd b3=aa slice=cc\n"
            "after_lo=aabb1234\n"
            "after_b2=aaee1234\n"
            "pkt=5adeadbeef tag=5a hi=dead\n");
}

TEST(SvppTypesExprIeeeTest, TaggedUnionConstructionMatchesAndCaseMatches) {
  constexpr const char* kSrc = R"sv(
    typedef union tagged {
      void Invalid;
      int Valid;
    } maybe_int_t;

    module top;
      function automatic maybe_int_t make_val(bit ok, int x);
        if (ok)
          return tagged Valid x;
        else
          return tagged Invalid;
      endfunction

      initial begin
        maybe_int_t a, b;
        int extracted;
        a = make_val(1'b0, 0);
        b = make_val(1'b1, 42);
        $display("a_inv=%0d a_val=%0d b_val=%0d b_42=%0d b_99=%0d",
                 (a matches tagged Invalid),
                 (a matches tagged Valid),
                 (b matches tagged Valid),
                 (b matches tagged Valid 42),
                 (b matches tagged Valid 99));

        extracted = -1;
        if (b matches tagged Valid .v &&& v > 10) begin
          extracted = v;
        end
        $display("extracted=%0d", extracted);

        case (a) matches
          tagged Invalid: $display("a=INV");
          tagged Valid .v: $display("a=VAL(%0d)", v);
        endcase

        case (b) matches
          tagged Invalid: $display("b=INV");
          tagged Valid .v: $display("b=VAL(%0d)", v);
        endcase
        $finish;
      end
    endmodule
  )sv";

  const auto res = CompileAndRun(kSrc);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text,
            "a_inv=1 a_val=0 b_val=1 b_42=1 b_99=0\n"
            "extracted=42\n"
            "a=INV\n"
            "b=VAL(42)\n");
}

// =============================================================================
// 2. IEEE 1800-2023 §11.4.14 Streaming Operators ({>>{}} and {<<{}})
// =============================================================================

TEST(SvppTypesExprIeeeTest, StreamingOperatorsPackUnpackSliceAndCollections) {
  constexpr const char* kSrc = R"sv(
    module top;
      logic [7:0] a, b, c, d;
      logic [31:0] packed_w, swapped_w, swapped_byte_w;
      logic [7:0] bitrev;
      logic [15:0] nibrev, wide_left;
      logic [7:0] q[$];
      logic [7:0] da[];
      string sq[$];
      string joined;

      initial begin
        a = 8'hAA; b = 8'hBB; c = 8'hCC; d = 8'hDD;
        packed_w = {>>{a, b, c, d}};
        swapped_w = {<<8{packed_w}};
        swapped_byte_w = {<<byte{packed_w}};
        bitrev = {<<{8'b1011_0010}};
        nibrev = {<<4{16'h1234}};
        wide_left = {>>{8'hA5}};
        $display("p=%h sw=%h swb=%h br=%b nr=%h wl=%h",
                 packed_w, swapped_w, swapped_byte_w, bitrev, nibrev, wide_left);

        a = 0; b = 0; c = 0; d = 0;
        {<<8{a, b, c, d}} = 32'h1122_3344;
        $display("unpack=%h,%h,%h,%h", a, b, c, d);

        // Dynamic array & queue pack/unpack.
        q = '{8'h12, 8'h34, 8'h56, 8'h78};
        packed_w = {>>{q}};
        swapped_w = {<<8{q}};
        $display("q_pack=%h q_rev8=%h", packed_w, swapped_w);

        da = new[4];
        {>>{da}} = 32'hCAFE_BABE;
        $display("da=%h,%h,%h,%h", da[0], da[1], da[2], da[3]);

        // Unpack stream directly into a queue via RHS stream.
        q = {<<8{32'h0102_0304}};
        $display("q_sz=%0d q=%h,%h,%h,%h", q.size(), q[0], q[1], q[2], q[3]);

        // String queue concatenation pattern used in UVM 1.2 (`{>>{i}}`).
        sq.push_back("hello");
        sq.push_back("_");
        sq.push_back("uvm");
        joined = {>>{sq}};
        $display("str=%s", joined);
        $finish;
      end
    endmodule
  )sv";

  const auto res = CompileAndRun(kSrc);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text,
            "p=aabbccdd sw=ddccbbaa swb=ddccbbaa br=01001101 nr=4321 wl=a500\n"
            "unpack=44,33,22,11\n"
            "q_pack=12345678 q_rev8=78563412\n"
            "da=ca,fe,ba,be\n"
            "q_sz=4 q=04,03,02,01\n"
            "str=hello_uvm\n");
}

// =============================================================================
// 3. IEEE 1800-2023 §7.12 Array Locator, Ordering & Reduction Methods
// =============================================================================

TEST(SvppTypesExprIeeeTest, ArrayLocatorsReductionsAndOrderingAllContainers) {
  constexpr const char* kSrc = R"sv(
    typedef struct packed {
      logic [7:0] prio;
      logic [7:0] id;
    } job_t;

    module top;
      int fixed_arr[0:5];
      int q[$];
      int da[];
      int res[$];
      job_t jobs[$];

      initial begin
        fixed_arr[0] = 3;
        fixed_arr[1] = 1;
        fixed_arr[2] = 4;
        fixed_arr[3] = 1;
        fixed_arr[4] = 5;
        fixed_arr[5] = 2;

        // Locators on fixed array (with default `item`, custom iter, and `item.index`).
        res = fixed_arr.find with (item > 2);
        $display("find=%0d:%0d,%0d,%0d", res.size(), res[0], res[1], res[2]);
        res = fixed_arr.find_index(x) with (x == 1);
        $display("find_idx=%0d:%0d,%0d", res.size(), res[0], res[1]);
        res = fixed_arr.find_first with (item > 2);
        $display("first=%0d", res[0]);
        res = fixed_arr.find_first_index with (item > 2);
        $display("first_idx=%0d", res[0]);
        res = fixed_arr.find_last with (item > 2);
        $display("last=%0d", res[0]);
        res = fixed_arr.find_last_index with (item > 2);
        $display("last_idx=%0d", res[0]);
        res = fixed_arr.find with (item.index >= 4);
        $display("by_idx=%0d:%0d,%0d", res.size(), res[0], res[1]);

        res = fixed_arr.unique();
        $display("uniq=%0d:%0d,%0d,%0d,%0d,%0d", res.size(), res[0], res[1], res[2], res[3], res[4]);
        res = fixed_arr.unique_index();
        $display("uniq_idx=%0d:%0d,%0d,%0d,%0d,%0d", res.size(), res[0], res[1], res[2], res[3], res[4]);
        res = fixed_arr.min();
        $display("min=%0d", res[0]);
        res = fixed_arr.max();
        $display("max=%0d", res[0]);

        // Reductions on fixed array (plain and with `with (expr)`).
        $display("sum=%0d sum2=%0d prod=%0d",
                 fixed_arr.sum(),
                 fixed_arr.sum with (item * 10),
                 fixed_arr.product());

        // Bitwise reductions on dynamic array.
        da = '{8'hF0, 8'hCC, 8'hAA};
        $display("and=%h or=%h xor=%h", da.and(), da.or(), da.xor());

        // In-place ordering on fixed array & dynamic array.
        fixed_arr.sort();
        $display("sort=%0d,%0d,%0d,%0d,%0d,%0d",
                 fixed_arr[0], fixed_arr[1], fixed_arr[2], fixed_arr[3], fixed_arr[4], fixed_arr[5]);
        fixed_arr.rsort();
        $display("rsort=%0d,%0d,%0d,%0d,%0d,%0d",
                 fixed_arr[0], fixed_arr[1], fixed_arr[2], fixed_arr[3], fixed_arr[4], fixed_arr[5]);
        fixed_arr.reverse();
        $display("rev=%0d,%0d,%0d,%0d,%0d,%0d",
                 fixed_arr[0], fixed_arr[1], fixed_arr[2], fixed_arr[3], fixed_arr[4], fixed_arr[5]);
        fixed_arr.shuffle();
        $display("shuf_sum=%0d", fixed_arr.sum());

        // Queue sort with struct field key `with (item.prio)`.
        jobs.push_back('{8'd30, 8'd1});
        jobs.push_back('{8'd10, 8'd2});
        jobs.push_back('{8'd20, 8'd3});
        jobs.sort with (item.prio);
        $display("jobs_sort=%0d,%0d,%0d", jobs[0].id, jobs[1].id, jobs[2].id);
        jobs.rsort with (item.prio);
        $display("jobs_rsort=%0d,%0d,%0d", jobs[0].id, jobs[1].id, jobs[2].id);
        $finish;
      end
    endmodule
  )sv";

  const auto res = CompileAndRun(kSrc);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text,
            "find=3:3,4,5\n"
            "find_idx=2:1,3\n"
            "first=3\n"
            "first_idx=0\n"
            "last=5\n"
            "last_idx=4\n"
            "by_idx=2:5,2\n"
            "uniq=5:3,1,4,5,2\n"
            "uniq_idx=5:0,1,2,4,5\n"
            "min=1\n"
            "max=5\n"
            "sum=16 sum2=160 prod=120\n"
            "and=00000080 or=000000fe xor=00000096\n"
            "sort=1,1,2,3,4,5\n"
            "rsort=5,4,3,2,1,1\n"
            "rev=1,1,2,3,4,5\n"
            "shuf_sum=16\n"
            "jobs_sort=2,3,1\n"
            "jobs_rsort=1,3,2\n");
}

// =============================================================================
// 4. IEEE 1800-2023 §13.5.2 Pass-by-Reference `ref` / `const ref`
// =============================================================================

TEST(SvppTypesExprIeeeTest, RefPassByReferenceLiveMutationAndContainers) {
  constexpr const char* kSrc = R"sv(
    module top;
      int shared_x;
      int q[$];
      int da[];
      int fixed_a[0:3];

      task automatic bump_and_wait(ref int x);
        x = x + 10;
        #5;
        x = x + 20;
      endtask

      task automatic outer_ref(ref int v);
        inner_ref(v);
      endtask

      task automatic inner_ref(ref int w);
        w = w * 3;
      endtask

      function automatic int mutate_containers(ref int rq[$], ref int rda[], ref int rfa[0:3],
                                               const ref int ro);
        rq.push_back(ro);
        rda[1] = ro + 1;
        rfa[2] = ro + 2;
        rfa.sort();
        return rq.size() + rda[1] + rfa[0];
      endfunction

      initial begin
        shared_x = 5;
        fork
          bump_and_wait(shared_x);
          begin
            #2;
            // Must observe live mutation BEFORE bump_and_wait finishes!
            $display("mid=%0d", shared_x);
          end
        join
        $display("after_task=%0d", shared_x);

        outer_ref(shared_x);
        $display("transitive=%0d", shared_x);

        q = '{1, 2};
        da = '{10, 20, 30};
        fixed_a[0] = 9; fixed_a[1] = 7; fixed_a[2] = 8; fixed_a[3] = 6;
        begin
          int ret;
          ret = mutate_containers(q, da, fixed_a, 50);
          $display("ret=%0d q_sz=%0d q_last=%0d da1=%0d fa=%0d,%0d,%0d,%0d",
                   ret, q.size(), q[2], da[1], fixed_a[0], fixed_a[1], fixed_a[2], fixed_a[3]);
        end
        $finish;
      end
    endmodule
  )sv";

  const auto res = CompileAndRun(kSrc);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text,
            "mid=15\n"
            "after_task=35\n"
            "transitive=105\n"
            "ret=60 q_sz=3 q_last=50 da1=51 fa=6,7,9,52\n");
}

TEST(SvppTypesExprIeeeTest, ConstRefRejectsWritesAndMutatingMethodsAtCompileTime) {
  constexpr const char* kBadScalar = R"sv(
    module top;
      function automatic void bad(const ref int x);
        x = 123;
      endfunction
      int v;
      initial bad(v);
    endmodule
  )sv";
  const auto r1 = svpp::frontend::CompileString("const_ref_scalar.sv", kBadScalar);
  EXPECT_FALSE(r1.has_value()) << "const ref scalar write must be rejected at compile time";

  constexpr const char* kBadIndex = R"sv(
    module top;
      function automatic void bad(const ref int arr[]);
        arr[0] = 9;
      endfunction
      int a[];
      initial bad(a);
    endmodule
  )sv";
  const auto r2 = svpp::frontend::CompileString("const_ref_index.sv", kBadIndex);
  EXPECT_FALSE(r2.has_value()) << "const ref element write must be rejected at compile time";

  constexpr const char* kBadQueueMethod = R"sv(
    module top;
      function automatic void bad(const ref int q[$]);
        q.push_back(7);
      endfunction
      int qq[$];
      initial bad(qq);
    endmodule
  )sv";
  const auto r3 = svpp::frontend::CompileString("const_ref_qmethod.sv", kBadQueueMethod);
  EXPECT_FALSE(r3.has_value()) << "const ref queue push_back must be rejected at compile time";

  constexpr const char* kBadSort = R"sv(
    module top;
      function automatic void bad(const ref int q[$]);
        q.sort();
      endfunction
      int qq[$];
      initial bad(qq);
    endmodule
  )sv";
  const auto r4 = svpp::frontend::CompileString("const_ref_sort.sv", kBadSort);
  EXPECT_FALSE(r4.has_value()) << "const ref sort must be rejected at compile time";
}

// =============================================================================
// 5. IEEE 1800-2023 §10.6.1 Procedural `assign` / `deassign` + `force`/`release`
// =============================================================================

TEST(SvppTypesExprIeeeTest, ProceduralAssignDeassignAndForceReleaseInterop) {
  constexpr const char* kSrc = R"sv(
    module top;
      logic [7:0] a, b, q;
      initial begin
        a = 8'h10;
        b = 8'h05;
        q = 8'h01;
        $display("init=%h", q);

        assign q = a + b;
        $display("assigned=%h", q);

        // Procedural blocking & NBA writes must be ignored while assigned.
        q = 8'h99;
        $display("after_blk=%h", q);
        q <= 8'h88;
        #1;
        $display("after_nba=%h", q);

        // RHS change immediately updates procedurally assigned target.
        a = 8'h20;
        #1;
        $display("after_a=%h", q);

        // `force` overrides procedural `assign`; `release` restores it!
        force q = 8'hFF;
        $display("forced=%h", q);
        b = 8'h07;
        #1;
        $display("forced_b=%h", q);
        release q;
        $display("released=%h", q);

        // `deassign` holds current value and stops tracking RHS; normal writes resume.
        deassign q;
        a = 8'h50;
        #1;
        $display("deassigned=%h", q);
        q = 8'h42;
        $display("normal=%h", q);
        $finish;
      end
    endmodule
  )sv";

  const auto res = CompileAndRun(kSrc);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text,
            "init=01\n"
            "assigned=15\n"
            "after_blk=15\n"
            "after_nba=15\n"
            "after_a=25\n"
            "forced=ff\n"
            "forced_b=ff\n"
            "released=27\n"
            "deassigned=27\n"
            "normal=42\n");
}

// =============================================================================
// 6. IEEE 1800-2023 §11.6 / §11.8 Context Width & Signedness + `$bits(type)`
// =============================================================================

TEST(SvppTypesExprIeeeTest, ContextDeterminedWidthSignednessAndBitsOfType) {
  constexpr const char* kSrc = R"sv(
    typedef struct packed {
      logic [11:0] hi;
      logic [3:0]  lo;
    } s16_t;

    typedef union packed {
      logic [23:0] raw;
      logic [2:0][7:0] b;
    } u24_t;

    module top;
      localparam int B_BYTE   = $bits(byte);
      localparam int B_INT    = $bits(int);
      localparam int B_LOGIC  = $bits(logic [15:0]);
      localparam int B_STRUCT = $bits(s16_t);
      localparam int B_UNION  = $bits(u24_t);

      logic [3:0] a, b;
      logic [7:0] y_ctx, y_self, y_mixed, y_signed_sum, y_s2u;
      logic [7:0] y_scast, y_ucast, y_wcast, y_tern;
      logic signed [7:0] y_s_arith, y_ashr_s;
      logic [7:0] y_ashr_u;
      bit sel;

      initial begin
        a = 4'hF;
        b = 4'h3;
        // Context-determined shift LHS: `(a + b)` widens to 8-bit -> 18 >> 1 = 9!
        y_ctx = (a + b) >> 1;
        // Self-determined inside concat: `a + b` wraps at 4 bits -> 4'h2!
        y_self = {4'h0, (a + b)};
        // Mixed signed + unsigned -> unsigned (8 + 1 = 9, NOT -7).
        y_mixed = 4'sb1000 + 4'b0001;
        // All-signed sum assigned to wider unsigned LHS -> -8 + -1 = -9 = 8'hF7.
        y_signed_sum = 4'sb1000 + 4'sb1111;
        // Signed RHS extends by its OWN sign even on unsigned wider LHS -> 8'hF8.
        y_s2u = 4'sb1000;
        // `signed'(4'b1000)`: operand is self-determined 4-bit, becomes -8, sign-extends to 8'hF8!
        y_scast = signed'(4'b1000);
        // `unsigned'(4'sb1000)`: becomes 4'd8 unsigned, zero-extends to 8'h08!
        y_ucast = unsigned'(4'sb1000);
        // Size cast `8'(4'hF + 4'h1)` -> 8'h10.
        y_wcast = 8'(4'hF + 4'h1);
        // Mixed signed/unsigned ternary: unsigned result -> 8'h0F (NOT 8'hFF).
        sel = 1'b1;
        y_tern = sel ? 4'sb1111 : 4'b0001;
        // Mixed signed/unsigned assigned to SIGNED LHS still evaluates RHS unsigned -> +15!
        y_s_arith = 4'sb1110 + 4'b0001;
        // `>>>` arithmetic shift signed vs unsigned.
        y_ashr_s = $signed(8'h80) >>> 2;
        y_ashr_u = $unsigned(8'h80) >>> 2;

        $display("ctx=%h self=%h mix=%h ssum=%h s2u=%h",
                 y_ctx, y_self, y_mixed, y_signed_sum, y_s2u);
        $display("scast=%h ucast=%h wcast=%h tern=%h sarith=%0d",
                 y_scast, y_ucast, y_wcast, y_tern, y_s_arith);
        $display("ashr_s=%h ashr_u=%h", y_ashr_s, y_ashr_u);
        $display("lp_bits=%0d,%0d,%0d,%0d,%0d",
                 B_BYTE, B_INT, B_LOGIC, B_STRUCT, B_UNION);
        $display("rt_bits=%0d,%0d,%0d,%0d,%0d",
                 $bits(byte), $bits(int), $bits(logic [15:0]), $bits(s16_t), $bits(u24_t));
        $finish;
      end
    endmodule
  )sv";

  const auto res = CompileAndRun(kSrc);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text,
            "ctx=09 self=02 mix=09 ssum=f7 s2u=f8\n"
            "scast=f8 ucast=08 wcast=10 tern=0f sarith=15\n"
            "ashr_s=e0 ashr_u=20\n"
            "lp_bits=8,32,16,16,24\n"
            "rt_bits=8,32,16,16,24\n");
}

// =============================================================================
// 7. Upstream Accellera UVM 1.2 Parser Idioms End-to-End
// =============================================================================

TEST(SvppTypesExprIeeeTest, Uvm12BlockLocalTypedefNamedArgsAndStickyTypeParams) {
  constexpr const char* kSrc = R"sv(
    class Wrapper #(type T = int);
      T data;
      function new(T d = 0);
        this.data = d;
      endfunction
    endclass

    class Pair #(type A = int, B = Wrapper#(A));
      A a;
      B b;
      function new(int x = 1, int y = 2);
        this.a = x;
        this.b = new(.d(y));
      endfunction
    endclass

    module top;
      function automatic int sub_named(int x = 10, int y = 3);
        return x - y;
      endfunction

      initial begin
        Pair #(int) p;
        // Block-local typedef inside `begin ... end` (UVM `uvm_field_utils_begin` idiom).
        begin
          typedef struct packed {
            logic [7:0] hi;
            logic [7:0] lo;
          } local_pair_t;
          local_pair_t lp;
          lp.hi = 8'h12;
          lp.lo = 8'h34;
          $display("local_td=%h bits=%0d", lp, $bits(local_pair_t));
        end

        // Named constructor arguments & sticky `type` parameter defaults.
        p = new(.y(77), .x(11));
        $display("pair=%0d,%0d", p.a, p.b.data);

        // Named function arguments & omitted positional default.
        $display("named=%0d omitted=%0d",
                 sub_named(.y(4), .x(25)),
                 sub_named(, 6));
        $finish;
      end
    endmodule
  )sv";

  const auto res = CompileAndRun(kSrc);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text,
            "local_td=1234 bits=16\n"
            "pair=11,77\n"
            "named=21 omitted=4\n");
}

}  // namespace
