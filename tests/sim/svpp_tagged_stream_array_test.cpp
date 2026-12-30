// =============================================================================
// tests/sim/svpp_tagged_stream_array_test.cpp — IEEE 1800-2023 Abstract/const/
//                                               extern OOP, tagged union Pattern
//                                               Matching, Streaming Pack/Unpack
//                                               & Complete §7.12 Array Methods
// =============================================================================

#include <gtest/gtest.h>

#include <string>

#include "svpp/frontend/lower.hpp"
#include "svpp/sim/kernel.hpp"

namespace {

using svpp::Result;
using svpp::sim::RunResult;

Result<RunResult> CompileAndRun(const std::string& src) {
  auto design = svpp::frontend::CompileString("tagged_stream_array_test.sv", src);
  if (!design.has_value()) {
    return std::unexpected(design.error());
  }
  svpp::sim::Kernel kernel(*design);
  return kernel.Run();
}

// =============================================================================
// 5. Abstract Classes, Instance const & extern Out-of-Block Methods (§8.19/§8.21/§8.24)
// =============================================================================

TEST(SvppTaggedStreamArrayTest, AbstractConstExternCompileSema) {
  const auto res = CompileAndRun(R"sv(
virtual class Shape;
  const int id;
  const int base_scale = 2;
  function new(int i);
    id = i;
  endfunction
  pure virtual function int area();
  extern function int scaled_area();
endclass

function int Shape::scaled_area();
  return area() * base_scale;
endfunction

class Rect extends Shape;
  int w, h;
  extern function new(int i, int width, int height);
  extern virtual function int area();
endclass

function Rect::new(int i, int width, int height);
  super.new(i);
  w = width;
  h = height;
endfunction

function int Rect::area();
  return w * h;
endfunction

class ParamBox #(type T = int);
  const T item;
  extern function new(T v);
  extern function T get();
endclass

function ParamBox#(T)::new(T v);
  item = v;
endfunction

function T ParamBox#(T)::get();
  return item;
endfunction

module top;
  initial begin
    Rect r;
    Shape s;
    ParamBox#(int) bi;
    ParamBox#(byte) bb;
    r = new(7, 4, 5);
    s = r;
    bi = new(123);
    bb = new(8'sd42);
    $display("ABS id=%0d area=%0d scaled=%0d bi=%0d bb=%0d",
             s.id, s.area(), s.scaled_area(), bi.get(), bb.get());
    $finish;
  end
endmodule
)sv");
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text, "ABS id=7 area=20 scaled=40 bi=123 bb=42\n");
}

TEST(SvppTaggedStreamArrayTest, AbstractConstExternRuntime4State) {
  const auto res = CompileAndRun(R"sv(
virtual class BusAgent #(int W = 8);
  const logic [W-1:0] mask;
  extern function new(logic [W-1:0] m);
  pure virtual function logic [W-1:0] apply(logic [W-1:0] v);
endclass

function BusAgent#(W)::new(logic [W-1:0] m);
  mask = m;
endfunction

class MaskAgent #(int W = 8) extends BusAgent#(W);
  extern function new(logic [W-1:0] m);
  extern virtual function logic [W-1:0] apply(logic [W-1:0] v);
endclass

function MaskAgent#(W)::new(logic [W-1:0] m);
  super.new(m);
endfunction

function logic [W-1:0] MaskAgent#(W)::apply(logic [W-1:0] v);
  return v & mask;
endfunction

module top;
  initial begin
    MaskAgent#(8) ma;
    BusAgent#(8) ba;
    logic [7:0] out;
    ma = new(8'b1111_00x1);
    ba = ma;
    out = ba.apply(8'b1010_1111);
    $display("EXT4S eq=%0d mask_eq=%0d", (out === 8'b1010_00x1), (ba.mask === 8'b1111_00x1));
    $finish;
  end
endmodule
)sv");
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text, "EXT4S eq=1 mask_eq=1\n");
}

TEST(SvppTaggedStreamArrayTest, AbstractConstExternPolymorphismGenerics) {
  const auto res = CompileAndRun(R"sv(
virtual class Op;
  const int bias;
  function new(int b); bias = b; endfunction
  pure virtual function int eval(int x);
endclass

class AddOp extends Op;
  extern function new(int b);
  extern virtual function int eval(int x);
endclass

function AddOp::new(int b); super.new(b); endfunction
function int AddOp::eval(int x); return x + bias; endfunction

class MulOp extends Op;
  extern function new(int b);
  extern virtual function int eval(int x);
endclass

function MulOp::new(int b); super.new(b); endfunction
function int MulOp::eval(int x); return x * bias; endfunction

module top;
  initial begin
    Op ops[$];
    AddOp a;
    MulOp m;
    int total;
    a = new(10);
    m = new(3);
    total = 0;
    ops.push_back(a);
    ops.push_back(m);
    foreach (ops[i]) begin
      total = total + ops[i].eval(5);
    end
    $display("POLY_ABS total=%0d", total);
    $finish;
  end
endmodule
)sv");
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text, "POLY_ABS total=30\n");
}

TEST(SvppTaggedStreamArrayTest, AbstractConstExternErrorNegSafety) {
  // 1. Direct `new` on `virtual class` rejected (§8.21).
  EXPECT_FALSE(svpp::frontend::CompileString("new_abstract.sv", R"sv(
virtual class AbstractA;
  pure virtual function int f();
endclass
module top;
  initial begin
    AbstractA a;
    a = new();
  end
endmodule
)sv")
                   .has_value());

  // 2. Concrete subclass missing `pure virtual` override rejected (§8.21).
  EXPECT_FALSE(svpp::frontend::CompileString("missing_pure_override.sv", R"sv(
virtual class AbstractB;
  pure virtual function int compute();
endclass
class BadConcrete extends AbstractB;
  int x;
endclass
module top;
  initial begin
    BadConcrete b;
    b = new();
  end
endmodule
)sv")
                   .has_value());

  // 3. `pure virtual` method inside non-virtual class rejected (§8.21).
  EXPECT_FALSE(svpp::frontend::CompileString("pure_in_concrete.sv", R"sv(
class NonAbstract;
  pure virtual function void f();
endclass
module top; endmodule
)sv")
                   .has_value());

  // 4. Writing instance `const` field in a non-constructor method rejected (§8.19).
  EXPECT_FALSE(svpp::frontend::CompileString("write_const_in_method.sv", R"sv(
class ConstHolder;
  const int id;
  function new(int i); id = i; endfunction
  function void mutate(int v); id = v; endfunction
endclass
module top; endmodule
)sv")
                   .has_value());

  // 5. Writing instance `const` field from outside the class rejected (§8.19).
  EXPECT_FALSE(svpp::frontend::CompileString("write_const_outside.sv", R"sv(
class ConstHolder2;
  const int id;
  function new(int i); id = i; endfunction
endclass
module top;
  initial begin
    ConstHolder2 c;
    c = new(5);
    c.id = 9;
  end
endmodule
)sv")
                   .has_value());

  // 6. Writing global `const` field (with declaration initializer) inside `new()` rejected (§8.19).
  EXPECT_FALSE(svpp::frontend::CompileString("write_global_const_in_new.sv", R"sv(
class GlobalConstHolder;
  const int k = 10;
  function new(); k = 20; endfunction
endclass
module top; endmodule
)sv")
                   .has_value());
}

// =============================================================================
// 6. tagged union Construction, Runtime Tag Safety & Pattern Matching (§7.3.2 / §12.6)
// =============================================================================

TEST(SvppTaggedStreamArrayTest, TaggedUnionMatchesCompileSema) {
  const auto res = CompileAndRun(R"sv(
typedef union tagged {
  void Invalid;
  int Valid;
  struct {
    logic [7:0] a;
    logic [7:0] b;
  } Pair;
} opt_t;

module top;
  function automatic int classify(opt_t u);
    int r;
    r = -1;
    case (u) matches
      tagged Invalid: r = 0;
      tagged Valid .v &&& (v > 100): r = v + 1000;
      tagged Valid .v: r = v;
      tagged Pair '{.x, .y} &&& (x > 0): r = int'(x) * 256 + int'(y);
      tagged Pair '{.x, .y}: r = int'(y);
      default: r = -99;
    endcase
    return r;
  endfunction

  initial begin
    opt_t u_inv, u_v1, u_v2, u_p1, u_p2;
    int got;

    u_inv = tagged Invalid;
    u_v1 = tagged Valid 42;
    u_v2 = tagged Valid 150;
    u_p1 = tagged Pair '{a: 8'h12, b: 8'h34};
    u_p2 = tagged Pair '{a: 8'h00, b: 8'h5A};

    // Active member direct reads.
    $display("READ v=%0d pa=%h pb=%h", u_v1.Valid, u_p1.Pair.a, u_p1.Pair.b);

    // `if (u matches ... &&& ...)` pattern matching.
    got = -1;
    if (u_v1 matches tagged Valid .v &&& (v > 10)) begin
      got = v;
    end
    $display("IF_MATCH got=%0d", got);

    // `case (u) matches` with struct destructuring and `&&&` guard fallthrough.
    $display("CASE inv=%0d v1=%0d v2=%0d p1=%h p2=%h",
             classify(u_inv), classify(u_v1), classify(u_v2),
             classify(u_p1), classify(u_p2));
    $finish;
  end
endmodule
)sv");
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text,
            "READ v=42 pa=12 pb=34\n"
            "IF_MATCH got=42\n"
            "CASE inv=0 v1=42 v2=1150 p1=00001234 p2=0000005a\n");
}

TEST(SvppTaggedStreamArrayTest, TaggedUnionMatchesRuntime4State) {
  const auto res = CompileAndRun(R"sv(
typedef union tagged {
  void Empty;
  struct {
    logic [7:0] hi;
    logic [7:0] lo;
  } Pair4;
} opt4_t;

module top;
  initial begin
    opt4_t u;
    logic [7:0] rx, ry;
    u = tagged Pair4 '{hi: 8'b1010_x01z, lo: 8'b01z1_110x};
    rx = 8'h00;
    ry = 8'h00;
    case (u) matches
      tagged Pair4 '{.x, .y}: begin
        rx = x;
        ry = y;
      end
      default: ;
    endcase
    $display("TAG4S rd=%0d,%0d match=%0d,%0d",
             (u.Pair4.hi === 8'b1010_x01z),
             (u.Pair4.lo === 8'b01z1_110x),
             (rx === 8'b1010_x01z),
             (ry === 8'b01z1_110x));
    $finish;
  end
endmodule
)sv");
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text, "TAG4S rd=1,1 match=1,1\n");
}

TEST(SvppTaggedStreamArrayTest, TaggedUnionMatchesPolymorphismGenerics) {
  const auto res = CompileAndRun(R"sv(
typedef union tagged {
  void None;
  int Some;
  struct {
    logic [7:0] a;
    logic [7:0] b;
  } Pair;
} maybe_t;

class MaybeBox;
  maybe_t val;
  function new(maybe_t init_v);
    val = init_v;
  endfunction
  virtual function int unwrap_or(int fallback);
    if (val matches tagged Some .v &&& (v >= 0)) begin
      return v;
    end
    if (val matches tagged Pair '{.x, .y} &&& (x > 8'h00)) begin
      return int'(x) + int'(y);
    end
    return fallback;
  endfunction
endclass

module top;
  initial begin
    MaybeBox b1, b2, b3;
    b1 = new(tagged None);
    b2 = new(tagged Some 77);
    b3 = new(tagged Pair '{a: 8'd10, b: 8'd25});
    $display("BOX %0d,%0d,%0d", b1.unwrap_or(-1), b2.unwrap_or(-1), b3.unwrap_or(-1));
    $finish;
  end
endmodule
)sv");
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text, "BOX -1,77,35\n");
}

TEST(SvppTaggedStreamArrayTest, TaggedUnionMatchesErrorNegSafety) {
  // 1. Runtime tag-mismatch error when reading inactive member `Valid` while `Invalid` is active.
  {
    const auto res = CompileAndRun(R"sv(
typedef union tagged {
  void Invalid;
  int Valid;
} opt_t;
module top;
  initial begin
    opt_t u;
    int x;
    u = tagged Invalid;
    x = u.Valid;
    $display("x=%0d", x);
  end
endmodule
)sv");
    ASSERT_FALSE(res.has_value());
    EXPECT_NE(res.error().message.find("inactive tagged union member"), std::string::npos);
  }

  // 2. Runtime tag-mismatch error when reading nested `Pair.a` while `Valid` is active.
  {
    const auto res = CompileAndRun(R"sv(
typedef union tagged {
  void Invalid;
  int Valid;
  struct {
    logic [7:0] a;
    logic [7:0] b;
  } Pair;
} opt_t;
module top;
  initial begin
    opt_t u;
    logic [7:0] x;
    u = tagged Valid 9;
    x = u.Pair.a;
    $display("x=%h", x);
  end
endmodule
)sv");
    ASSERT_FALSE(res.has_value());
    EXPECT_NE(res.error().message.find("inactive tagged union member"), std::string::npos);
  }

  // 3. Compile-time rejection of unknown tagged union member name.
  EXPECT_FALSE(svpp::frontend::CompileString("bad_tagged_member.sv", R"sv(
typedef union tagged {
  void Invalid;
  int Valid;
} opt_t;
module top;
  initial begin
    opt_t u;
    u = tagged Missing 1;
  end
endmodule
)sv")
                   .has_value());
}

// =============================================================================
// 7. Streaming Pack/Unpack with Slices, DynArrays/Queues & Nested Structs (§11.4.14)
// =============================================================================

TEST(SvppTaggedStreamArrayTest, StreamingSliceDynStructCompileSema) {
  const auto res = CompileAndRun(R"sv(
typedef struct {
  logic [7:0] kind;
  logic [7:0] flags;
} hdr_t;

typedef struct {
  hdr_t hdr;
  logic [15:0] len;
} frame_t;

module top;
  logic [7:0] a, b;
  logic [15:0] rev8, nib_fwd;
  logic [3:0] arr[4];
  logic [7:0] q[$];
  logic [7:0] da[];
  logic [31:0] packed_q, packed_frame;
  frame_t f_in, f_out;

  initial begin
    a = 8'h12;
    b = 8'h34;
    rev8 = {<< 8 {a, b}};

    arr[0] = 4'hA; arr[1] = 4'hB; arr[2] = 4'hC; arr[3] = 4'hD;
    nib_fwd = {>> 4 {arr}};

    q = '{8'h11, 8'h22, 8'h33, 8'h44};
    packed_q = {<< byte {q}};
    $display("BASIC rev8=%h nib=%h pq=%h", rev8, nib_fwd, packed_q);

    // Auto-resizing dynamic array & queue on streaming unpack!
    {>> {da}} = 32'hDEADBEEF;
    q = {<< 8 {32'h0102_0304}};
    $display("RESIZE da_sz=%0d da=%h,%h,%h,%h q_sz=%0d q=%h,%h,%h,%h",
             da.size(), da[0], da[1], da[2], da[3],
             q.size(), q[0], q[1], q[2], q[3]);

    // Nested unpacked struct pack & unpack round-trip!
    f_in.hdr.kind = 8'h5A;
    f_in.hdr.flags = 8'hC3;
    f_in.len = 16'h01FF;
    packed_frame = {>> {f_in}};
    {>> {f_out}} = packed_frame;
    $display("STRUCT pf=%h kind=%h flags=%h len=%h",
             packed_frame, f_out.hdr.kind, f_out.hdr.flags, f_out.len);
    $finish;
  end
endmodule
)sv");
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text,
            "BASIC rev8=3412 nib=abcd pq=44332211\n"
            "RESIZE da_sz=4 da=de,ad,be,ef q_sz=4 q=04,03,02,01\n"
            "STRUCT pf=5ac301ff kind=5a flags=c3 len=01ff\n");
}

TEST(SvppTaggedStreamArrayTest, StreamingSliceDynStructRuntime4State) {
  const auto res = CompileAndRun(R"sv(
module top;
  logic [15:0] src, rev4, fwd8;
  logic [7:0] da[];
  logic [7:0] q[$];
  initial begin
    src = 16'b101x_01z0_1100_xz10;
    rev4 = {<< 4 {src}};
    fwd8 = {>> 8 {src}};
    {>> {da}} = src;
    q = {<< 8 {src}};
    $display("STR4S rev4=%0d fwd8=%0d da0=%0d da1=%0d q0=%0d q1=%0d",
             (rev4 === 16'bxz10_1100_01z0_101x),
             (fwd8 === src),
             (da[0] === 8'b101x_01z0),
             (da[1] === 8'b1100_xz10),
             (q[0] === 8'b1100_xz10),
             (q[1] === 8'b101x_01z0));
    $finish;
  end
endmodule
)sv");
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text, "STR4S rev4=1 fwd8=1 da0=1 da1=1 q0=1 q1=1\n");
}

TEST(SvppTaggedStreamArrayTest, StreamingSliceDynStructPolymorphismGenerics) {
  const auto res = CompileAndRun(R"sv(
class StreamCodec #(int SLICE = 8, type T = byte);
  logic [7:0] payload[$];
  function logic [31:0] pack_rev();
    return {<< SLICE {payload}};
  endfunction
  function logic [31:0] pack_by_type();
    return {<< T {payload}};
  endfunction
  function void unpack_from(logic [31:0] word);
    {>> {payload}} = word;
  endfunction
endclass

module param_swapper #(parameter int S = 4) (
  input logic [15:0] in_v,
  output logic [15:0] out_v
);
  always_comb out_v = {<< S {in_v}};
endmodule

module top;
  logic [15:0] mod_out;
  param_swapper #(.S(4)) u_sw(.in_v(16'h1234), .out_v(mod_out));

  initial begin
    StreamCodec #(8, byte) c8;
    StreamCodec #(16, shortint) c16;
    c8 = new();
    c16 = new();
    #2;
    c8.unpack_from(32'hAABB_CCDD);
    c16.unpack_from(32'h1122_3344);
    $display("GEN mod=%h c8=%h,%h c16=%h,%h sz=%0d",
             mod_out, c8.pack_rev(), c8.pack_by_type(),
             c16.pack_rev(), c16.pack_by_type(), c8.payload.size());
    $finish;
  end
endmodule
)sv");
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text, "GEN mod=4321 c8=ddccbbaa,ddccbbaa c16=33441122,33441122 sz=4\n");
}

TEST(SvppTaggedStreamArrayTest, StreamingSliceDynStructErrorNegSafety) {
  // 1. Packing too many source bits into narrower packed target rejected (§11.4.14.3).
  EXPECT_FALSE(svpp::frontend::CompileString("stream_pack_overflow.sv", R"sv(
module top;
  logic [7:0] narrow;
  logic [15:0] wide;
  initial narrow = {>> {wide}};
endmodule
)sv")
                   .has_value());

  // 2. Unpacking too few source bits into wider packed targets rejected (§11.4.14.3).
  EXPECT_FALSE(svpp::frontend::CompileString("stream_unpack_underflow.sv", R"sv(
module top;
  initial begin
    logic [7:0] a, b;
    logic [7:0] src;
    src = 8'hFF;
    {>> {a, b}} = src;
  end
endmodule
)sv")
                   .has_value());

  // 3. Non-positive slice size rejected (§11.4.14.2).
  EXPECT_FALSE(svpp::frontend::CompileString("stream_zero_slice.sv", R"sv(
module top;
  logic [15:0] x, y;
  initial y = {<< 0 {x}};
endmodule
)sv")
                   .has_value());
}

// =============================================================================
// 8. Complete Array Locator, Ordering & Reduction Methods (IEEE §7.12)
// =============================================================================

TEST(SvppTaggedStreamArrayTest, ArrayLocatorSortReduceCompileSema) {
  const auto res = CompileAndRun(R"sv(
module top;
  int fixed_arr[6];
  int dyn_arr[];
  int q[$];
  int aa_int[int];
  int aa_str[string];
  int res_q[$];
  int idx_q[$];
  string sidx_q[$];

  initial begin
    fixed_arr = '{30, 10, 40, 10, 50, 20};
    dyn_arr = new[4];
    dyn_arr[0] = 4; dyn_arr[1] = 2; dyn_arr[2] = 6; dyn_arr[3] = 2;
    q = '{8, 3, 5, 3};
    aa_int[10] = 100; aa_int[20] = 50; aa_int[30] = 100; aa_int[40] = 25;
    aa_str["alpha"] = 5; aa_str["beta"] = 15; aa_str["gamma"] = 15;

    // Locators across fixed, dynamic, queue, int-assoc & string-assoc arrays!
    res_q = fixed_arr.find(x) with (x >= 30);
    idx_q = fixed_arr.find_index with (item == 10);
    $display("FIND sz=%0d v=%0d,%0d,%0d idx=%0d,%0d",
             res_q.size(), res_q[0], res_q[1], res_q[2], idx_q[0], idx_q[1]);

    res_q = fixed_arr.find_first with (item > 25);
    idx_q = fixed_arr.find_first_index with (item > 25);
    $display("FIRST v=%0d i=%0d", res_q[0], idx_q[0]);

    res_q = fixed_arr.find_last with (item == 10);
    idx_q = fixed_arr.find_last_index with (item == 10);
    $display("LAST v=%0d i=%0d", res_q[0], idx_q[0]);

    res_q = dyn_arr.min();
    $display("DYN_MIN=%0d", res_q[0]);
    res_q = dyn_arr.max();
    $display("DYN_MAX=%0d", res_q[0]);
    res_q = dyn_arr.unique();
    idx_q = dyn_arr.unique_index();
    $display("DYN_UNIQ sz=%0d v=%0d,%0d,%0d idx=%0d,%0d,%0d",
             res_q.size(), res_q[0], res_q[1], res_q[2], idx_q[0], idx_q[1], idx_q[2]);

    // Associative array locators (int keys & string keys) + reductions!
    res_q = aa_int.find with (item >= 50 && item.index > 10);
    idx_q = aa_int.find_index with (item == 100);
    $display("AA_INT find=%0d,%0d idx=%0d,%0d sum=%0d",
             res_q[0], res_q[1], idx_q[0], idx_q[1], aa_int.sum());

    sidx_q = aa_str.find_index with (item == 15);
    res_q = aa_str.min();
    $display("AA_STR sidx=%s,%s min=%0d sum=%0d",
             sidx_q[0], sidx_q[1], res_q[0], aa_str.sum());

    // Ordering: reverse, sort, rsort, shuffle!
    q.reverse();
    $display("REV %0d,%0d,%0d,%0d", q[0], q[1], q[2], q[3]);
    q.sort();
    $display("SORT %0d,%0d,%0d,%0d", q[0], q[1], q[2], q[3]);
    q.rsort();
    $display("RSORT %0d,%0d,%0d,%0d", q[0], q[1], q[2], q[3]);
    q.shuffle();
    $display("SHUF_SUM=%0d", q.sum());

    // Reductions: sum, product, and, or, xor (bare and with expr)!
    $display("RED sum=%0d prod=%0d and=%0d or=%0d xor=%0d wsum=%0d",
             dyn_arr.sum(), dyn_arr.product(),
             dyn_arr.and(), dyn_arr.or(), dyn_arr.xor(),
             dyn_arr.sum() with (item * item));
    $finish;
  end
endmodule
)sv");
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text,
            "FIND sz=3 v=30,40,50 idx=1,3\n"
            "FIRST v=30 i=0\n"
            "LAST v=10 i=3\n"
            "DYN_MIN=2\n"
            "DYN_MAX=6\n"
            "DYN_UNIQ sz=3 v=4,2,6 idx=0,1,2\n"
            "AA_INT find=50,100 idx=10,30 sum=275\n"
            "AA_STR sidx=beta,gamma min=5 sum=35\n"
            "REV 3,5,3,8\n"
            "SORT 3,3,5,8\n"
            "RSORT 8,5,3,3\n"
            "SHUF_SUM=19\n"
            "RED sum=14 prod=96 and=0 or=6 xor=2 wsum=60\n");
}

TEST(SvppTaggedStreamArrayTest, ArrayLocatorSortReduceRuntime4State) {
  const auto res = CompileAndRun(R"sv(
module top;
  logic [7:0] a4[3];
  logic [7:0] empty_da[];
  logic [7:0] empty_q[$];
  int empty_aa[int];
  logic [7:0] r_sum, r_prod, r_and, r_or, r_xor;
  logic [7:0] eq[$];

  initial begin
    a4[0] = 8'b1100_0101;
    a4[1] = 8'b1010_x111;
    a4[2] = 8'b1111_0100;

    r_sum = a4.sum();
    r_prod = a4.product();
    r_and = a4.and();
    r_or = a4.or();
    r_xor = a4.xor();

    // 4-state bitwise: bit 3 is (0 & x & 0) == 0, (0 | x | 0) == x, (0 ^ x ^ 0) == x.
    // Arithmetic sum/product with any X produces all-X.
    $display("RED4S sum_x=%0d prod_x=%0d and=%0d or=%0d xor=%0d",
             (r_sum === 8'hxx),
             (r_prod === 8'hxx),
             (r_and === 8'b1000_0100),
             (r_or === 8'b1111_x111),
             (r_xor === 8'b1001_x110));

    // Empty container reductions return 0 and empty locators return size 0!
    eq = empty_q.min();
    $display("EMPTY da=%0d,%0d q=%0d,%0d aa=%0d min_sz=%0d",
             empty_da.sum(), empty_da.product(),
             empty_q.and(), empty_q.xor(),
             empty_aa.sum(), eq.size());
    $finish;
  end
endmodule
)sv");
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text,
            "RED4S sum_x=1 prod_x=1 and=1 or=1 xor=1\n"
            "EMPTY da=0,0 q=0,0 aa=0 min_sz=0\n");
}

TEST(SvppTaggedStreamArrayTest, ArrayLocatorSortReducePolymorphismGenerics) {
  const auto res = CompileAndRun(R"sv(
typedef struct packed {
  logic [7:0] id;
  logic [7:0] prio;
} entry_t;

class TaskItem;
  int id;
  int weight;
  function new(int i, int w);
    id = i;
    weight = w;
  endfunction
  virtual function int eff_weight();
    return weight;
  endfunction
endclass

class UrgentTask extends TaskItem;
  function new(int i, int w); super.new(i, w); endfunction
  virtual function int eff_weight();
    return weight * 2;
  endfunction
endclass

module top;
  entry_t ents[$];
  TaskItem tasks[$];
  TaskItem found_t[$];

  initial begin
    TaskItem t1, t2, t3;
    ents.push_back('{id: 8'd1, prio: 8'd30});
    ents.push_back('{id: 8'd2, prio: 8'd10});
    ents.push_back('{id: 8'd3, prio: 8'd20});
    ents.sort() with (item.prio);
    $display("STRUCT_SORT %0d,%0d,%0d sum=%0d",
             ents[0].id, ents[1].id, ents[2].id, ents.sum() with (int'(item.prio)));

    t1 = new(1, 5);
    t2 = UrgentTask::new(2, 10);
    t3 = new(3, 8);
    tasks.push_back(t1);
    tasks.push_back(t2);
    tasks.push_back(t3);
    tasks.rsort() with (item.weight);
    found_t = tasks.find_first with (item.weight == 8);
    $display("CLS_RSORT %0d,%0d,%0d find=%0d sum=%0d",
             tasks[0].id, tasks[1].id, tasks[2].id,
             found_t[0].id, tasks.sum() with (item.weight));
    $finish;
  end
endmodule
)sv");
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text,
            "STRUCT_SORT 2,3,1 sum=60\n"
            "CLS_RSORT 2,3,1 find=3 sum=23\n");
}

TEST(SvppTaggedStreamArrayTest, ArrayLocatorSortReduceErrorNegSafety) {
  // 1. `find()` without mandatory `with (expr)` clause rejected (§7.12.1).
  EXPECT_FALSE(svpp::frontend::CompileString("array_find_no_with.sv", R"sv(
module top;
  initial begin
    int q[$];
    int r[$];
    q = '{1, 2, 3};
    r = q.find();
  end
endmodule
)sv")
                   .has_value());

  // 2. Ordering method (`sort`) on associative array rejected (§7.12.2).
  EXPECT_FALSE(svpp::frontend::CompileString("array_sort_assoc.sv", R"sv(
module top;
  initial begin
    int aa[int];
    aa[1] = 10;
    aa.sort();
  end
endmodule
)sv")
                   .has_value());

  // 3. `reverse` with forbidden `with` clause rejected (§7.12.2).
  EXPECT_FALSE(svpp::frontend::CompileString("array_reverse_with.sv", R"sv(
module top;
  initial begin
    int q[$];
    q = '{1, 2, 3};
    q.reverse() with (item);
  end
endmodule
)sv")
                   .has_value());

  // 4. In-place ordering method (`sort`) on `const ref` array parameter rejected (§13.5.2).
  EXPECT_FALSE(svpp::frontend::CompileString("array_sort_const_ref.sv", R"sv(
module top;
  function automatic void bad_fn(const ref int q[$]);
    q.sort();
  endfunction
  initial begin
    int q[$];
    q = '{3, 1, 2};
    bad_fn(q);
  end
endmodule
)sv")
                   .has_value());
}

TEST(SvppTaggedStreamArrayTest, UnpackedStructArrayAndPartialMultiDimMemberPatterns) {
  const auto res = CompileAndRun(R"sv(
module top;
  typedef struct { logic [7:0] x; } inner_t;
  typedef struct {
    inner_t sub[2];
    int mat[2][3];
    logic [1:0][7:0] p2d;
  } outer_t;
  outer_t o, o2, o_cont;
  assign o_cont.mat[0] = '{11, 22, 33};
  initial begin
    int idx;
    o.sub[0] = '{x: 8'hAA};
    o.sub[1].x = 8'hBB;
    o.mat[0] = '{1, 2, 3};
    o.mat[1] = o.mat[0];
    o.p2d[1][3] = 1'b1;
    o2.sub = '{'{x: 8'h12}, '{x: 8'h34}};
    o2.mat = '{'{4, 5, 6}, '{7, 8, 9}};
    o2.p2d = '{8'h5A, 8'hC3};
    idx = 1;
    o2.mat[idx] = '{default: 7, 2: 99};
    #1;
    $display("R1 sub0=%h sub1=%h mat12=%0d p2d=%h", o.sub[0].x, o.sub[1].x, o.mat[1][2], o.p2d);
    $display("R2 sub=%h,%h m0=%0d,%0d,%0d m1=%0d,%0d,%0d p2d=%h cont=%0d,%0d,%0d",
             o2.sub[0].x, o2.sub[1].x,
             o2.mat[0][0], o2.mat[0][1], o2.mat[0][2],
             o2.mat[1][0], o2.mat[1][1], o2.mat[1][2],
             o2.p2d,
             o_cont.mat[0][0], o_cont.mat[0][1], o_cont.mat[0][2]);
    $finish;
  end
endmodule
)sv");
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text,
            "R1 sub0=aa sub1=bb mat12=3 p2d=xXxx\n"
            "R2 sub=12,34 m0=4,5,6 m1=7,7,99 p2d=5ac3 cont=11,22,33\n");
}

TEST(SvppTaggedStreamArrayTest, UnpackedStructRealStringArraysAndQueueTernaryPatterns) {
  const auto res = CompileAndRun(R"sv(
module top;
  typedef logic [1:0][7:0] p2d_t;
  typedef struct {
    real r_arr[2];
    string s_arr[2];
    p2d_t p_arr[2];
  } bag_t;

  bag_t b1, b2;
  logic [7:0] q_mod[$];
  string sq_mod[$];
  bit cond;

  initial begin
    logic [7:0] q_loc[$];
    p2d_t p_lit;
    b1.r_arr[0] = 3.25;
    b1.r_arr[1] = 1.5;
    b1.s_arr[0] = "hi";
    b1.s_arr[1] = "sv";
    b1.p_arr = '{'{8'h11, 8'h22}, '{8'h33, 8'h44}};
    b2.r_arr = b1.r_arr;
    b2.s_arr = b1.s_arr;
    p_lit = p2d_t'{8'h5A, 8'hC3};

    cond = 1'b1;
    q_mod = cond ? '{8'h11, 8'h22} : '{8'h33, 8'h44};
    q_loc = !cond ? '{8'hAA, 8'hBB} : '{8'hCC, 8'hDD};
    sq_mod = cond ? '{"alpha", "beta"} : '{"gamma", "delta"};

    $display("BAG r=%.2f,%.2f s=%s,%s p=%h,%h plit=%h",
             b2.r_arr[0], b2.r_arr[1], b2.s_arr[0], b2.s_arr[1],
             b1.p_arr[0], b1.p_arr[1], p_lit);
    $display("Q qm=%0d:%h,%h ql=%0d:%h,%h sq=%s,%s",
             q_mod.size(), q_mod[0], q_mod[1],
             q_loc.size(), q_loc[0], q_loc[1],
             sq_mod[0], sq_mod[1]);
    $finish;
  end
endmodule
)sv");
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text,
            "BAG r=3.25,1.50 s=hi,sv p=1122,3344 plit=5ac3\n"
            "Q qm=2:11,22 ql=2:cc,dd sq=alpha,beta\n");

  // Illegal subselect writes on real/string elements of unpacked struct arrays must be rejected.
  EXPECT_FALSE(svpp::frontend::CompileString("bad_struct_real_arr_bit.sv", R"sv(
module top;
  typedef struct { real r_arr[2]; } bag_t;
  bag_t b;
  initial b.r_arr[0][0] = 1'b1;
endmodule
)sv")
                   .has_value());
  EXPECT_FALSE(svpp::frontend::CompileString("bad_struct_str_arr_char.sv", R"sv(
module top;
  typedef struct { string s_arr[2]; } bag_t;
  bag_t b;
  initial b.s_arr[0][0] = 8'h41;
endmodule
)sv")
                   .has_value());
}

}  // namespace
