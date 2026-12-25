#include <gtest/gtest.h>

#include <filesystem>
#include <string>

#include "svpp/frontend/lower.hpp"
#include "svpp/sim/ir_cache_codegen.hpp"
#include "svpp/sim/kernel.hpp"

namespace svpp::sim {
namespace {

std::string RunSv(std::string_view name, std::string_view src) {
  auto design = frontend::CompileString(std::string(name), std::string(src));
  EXPECT_TRUE(design.has_value()) << design.error().Format();
  if (!design.has_value()) {
    return {};
  }
  Kernel k(*design);
  auto res = k.Run();
  EXPECT_TRUE(res.has_value()) << res.error().Format();
  return res.has_value() ? res->stdout_text : std::string{};
}

TEST(InsideRuntimeTest, StringLiteralsAndMethodCall) {
  const std::string out = RunSv("inside_str_lit.sv", R"(
class named_item;
  string nm;
  function new(string s);
    nm = s;
  endfunction
  function string get_name();
    return nm;
  endfunction
endclass

module top;
  initial begin
    automatic string s1 = "alpha";
    automatic string s2 = "gamma";
    automatic named_item a = new("beta");
    automatic named_item b = new("delta");
    $display("%0d %0d %0d %0d",
             s1 inside {"alpha", "beta"},
             s2 inside {"alpha", "beta"},
             a.get_name() inside {"alpha", "beta"},
             b.get_name() inside {"alpha", "beta"});
  end
endmodule
)");
  EXPECT_EQ(out, "1 0 1 0\n");
}

TEST(InsideRuntimeTest, StringContainersDynQueueAssocFixedAndNested2D) {
  const std::string out = RunSv("inside_str_containers.sv", R"(
module top;
  string mod_fixed[2];

  initial begin
    automatic string str_dyn[] = '{"a", "b"};
    automatic string str_q[$] = '{"c", "d"};
    string str_aa[int];
    string str_saa[string];
    string loc_fixed[2];
    string mat[][];

    str_aa[10] = "e";
    str_aa[20] = "f";
    str_saa["k_only"] = "v_only";
    mod_fixed[0] = "m0";
    mod_fixed[1] = "m1";
    loc_fixed[0] = "l0";
    loc_fixed[1] = "l1";

    mat = new[2];
    mat[0] = '{"x0", "x1"};
    mat[1] = '{"y0"};

    $display("dyn=%0d,%0d q=%0d,%0d aa=%0d,%0d saa=%0d,%0d mf=%0d,%0d lf=%0d,%0d mat=%0d,%0d,%0d",
             "b" inside {str_dyn}, "z" inside {str_dyn},
             "c" inside {str_q}, "z" inside {str_q},
             "f" inside {str_aa}, "10" inside {str_aa},
             "v_only" inside {str_saa}, "k_only" inside {str_saa},
             "m1" inside {mod_fixed}, "m2" inside {mod_fixed},
             "l0" inside {loc_fixed}, "l2" inside {loc_fixed},
             "x1" inside {mat}, "y0" inside {mat}, "z0" inside {mat});
  end
endmodule
)");
  EXPECT_EQ(out, "dyn=1,0 q=1,0 aa=1,0 saa=1,0 mf=1,0 lf=1,0 mat=1,1,0\n");
}

TEST(InsideRuntimeTest, StringInclusiveRangeAndRealMatching) {
  const std::string out = RunSv("inside_str_range_real.sv", R"(
module top;
  initial begin
    automatic string a = "a";
    automatic string b = "b";
    automatic string c = "cat";
    automatic string d = "d";
    automatic string e = "e";
    automatic real r = 2.5;
    automatic real rarr[] = '{1.25, 2.5, 3.75};
    $display("sr=%0d,%0d,%0d,%0d,%0d real=%0d,%0d,%0d,%0d",
             a inside {["b":"d"]},
             b inside {["b":"d"]},
             c inside {["b":"d"]},
             d inside {["b":"d"]},
             e inside {["b":"d"]},
             r inside {2.5, 4.0},
             r inside {1.0, 4.0},
             r inside {[2.0:3.0]},
             r inside {rarr});
  end
endmodule
)");
  EXPECT_EQ(out, "sr=0,1,1,1,0 real=1,0,1,1\n");
}

TEST(InsideRuntimeTest, IntegralContainersFixedArrayAnd4StateWildcard) {
  const std::string out = RunSv("inside_int_4state.sv", R"(
module top;
  int fixed_arr[3];
  int mat2d[2][2];

  function automatic bit check_ref(ref int a[3], input int v);
    return v inside {a};
  endfunction

  initial begin
    automatic int int_dyn[] = '{11, 22, 33};
    automatic int int_q[$] = '{44, 55};
    int int_aa[int];
    automatic logic [3:0] wild_arr[] = '{4'b10xx, 4'b0000};
    automatic logic [3:0] dom_arr[] = '{4'b1010, 4'b10xx};
    logic r_wild, r_unk, r_dom_lit, r_dom_arr;

    fixed_arr[0] = 100;
    fixed_arr[1] = 200;
    fixed_arr[2] = 300;
    mat2d[0][0] = 7;
    mat2d[0][1] = 8;
    mat2d[1][0] = 9;
    mat2d[1][1] = 10;
    int_aa[42] = 77;

    r_wild = 4'b1010 inside {wild_arr};
    r_unk = 4'b101x inside {4'b1010};
    r_dom_lit = 4'b101x inside {4'b1010, 4'b101x};
    r_dom_arr = 4'b101x inside {dom_arr};

    $display("dyn=%0d,%0d q=%0d,%0d aa=%0d,%0d fix=%0d,%0d ref=%0d,%0d m2d=%0d,%0d w=%b,%b,%b,%b",
             22 inside {int_dyn}, 99 inside {int_dyn},
             55 inside {int_q}, 66 inside {int_q},
             77 inside {int_aa}, 42 inside {int_aa},
             200 inside {fixed_arr}, 201 inside {fixed_arr},
             check_ref(fixed_arr, 300), check_ref(fixed_arr, 301),
             9 inside {mat2d}, 12 inside {mat2d},
             r_wild, r_unk, r_dom_lit, r_dom_arr);
  end
endmodule
)");
  EXPECT_EQ(out, "dyn=1,0 q=1,0 aa=1,0 fix=1,0 ref=1,0 m2d=1,0 w=1,x,1,1\n");
}

TEST(InsideRuntimeTest, NoFalsePositiveHandleCollisionWithScalars) {
  const std::string out = RunSv("inside_handle_collision.sv", R"(
module top;
  initial begin
    automatic int arr[] = '{99};
    automatic logic [63:0] one_var = 64'd1;
    $display("%0d %0d %0d %0d",
             99 inside {arr},
             99 inside {64'd1},
             99 inside {one_var},
             64'd1 inside {64'd1, 64'd2});
  end
endmodule
)");
  EXPECT_EQ(out, "1 0 0 1\n");
}

TEST(InsideRuntimeTest, EmptyContainersAndNullHandleReturnZero) {
  const std::string out = RunSv("inside_empty_containers.sv", R"(
module top;
  initial begin
    string empty_dyn[];
    string empty_q[$];
    string empty_aa[int];
    int empty_int[];
    $display("%0d %0d %0d %0d",
             "a" inside {empty_dyn},
             "a" inside {empty_q},
             "a" inside {empty_aa},
             0 inside {empty_int});
  end
endmodule
)");
  EXPECT_EQ(out, "0 0 0 0\n");
}

TEST(InsideRuntimeTest, CaseInsideStringsRangesAndContainers) {
  const std::string out = RunSv("case_inside_str.sv", R"(
module top;
  function automatic int classify(string s);
    string arr[] = '{"reg_a", "reg_b"};
    string q[$] = '{"q_x", "q_y"};
    case (s) inside
      "foo", "bar": return 1;
      ["m":"p"]:    return 2;
      arr:          return 3;
      q:            return 4;
      default:      return 9;
    endcase
  endfunction

  initial begin
    $display("%0d %0d %0d %0d %0d %0d",
             classify("foo"),
             classify("nancy"),
             classify("reg_b"),
             classify("q_x"),
             classify("zzz"),
             classify("bar"));
  end
endmodule
)");
  EXPECT_EQ(out, "1 2 3 4 9 1\n");
}

TEST(InsideRuntimeTest, ClassMemberStaticArrayAndFunctionReturnInInside) {
  const std::string out = RunSv("inside_class_fn.sv", R"(
typedef string str_arr_t[];

class reg_filter;
  string member_regs[];
  static string static_regs[];

  function new();
    member_regs = '{"r0", "r1"};
  endfunction

  function str_arr_t get_extra();
    str_arr_t res = '{"e0", "e1"};
    return res;
  endfunction

  function bit is_excluded(string nm);
    return (nm inside {member_regs}) ||
           (nm inside {static_regs}) ||
           (nm inside {get_extra()});
  endfunction
endclass

module top;
  function automatic str_arr_t global_names();
    str_arr_t res = '{"g0", "g1"};
    return res;
  endfunction

  initial begin
    automatic reg_filter rf = new();
    reg_filter::static_regs = '{"s0", "s1"};
    $display("%0d %0d %0d %0d %0d %0d %0d",
             rf.is_excluded("r1"),
             rf.is_excluded("s0"),
             rf.is_excluded("e1"),
             rf.is_excluded("miss"),
             "r0" inside {rf.member_regs},
             "g1" inside {global_names()},
             "e0" inside {rf.get_extra()});
  end
endmodule
)");
  EXPECT_EQ(out, "1 1 1 0 1 1 1\n");
}

TEST(InsideRuntimeTest, ContinuousAssignFixedArrayInsideAndIrCacheRoundTrip) {
  const auto design = frontend::CompileString("inside_cont_cache.sv", R"(
module top;
  int tbl[3];
  int x;
  logic hit;
  assign hit = x inside {tbl};

  initial begin
    tbl[0] = 5;
    tbl[1] = 15;
    tbl[2] = 25;
    x = 15;
    #1 $display("a=%0d", hit);
    x = 16;
    #1 $display("b=%0d", hit);
  end
endmodule
)");
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  Kernel k1(*design);
  const auto r1 = k1.Run();
  ASSERT_TRUE(r1.has_value()) << r1.error().Format();
  EXPECT_EQ(r1->stdout_text, "a=1\nb=0\n");

  const auto tmp =
      std::filesystem::temp_directory_path() / "svpp_inside_runtime_cache_roundtrip.ircache";
  const auto sst = SaveSimDesignCache(*design, tmp);
  ASSERT_TRUE(sst.has_value()) << sst.error().Format();
  const auto loaded = LoadSimDesignCache(tmp);
  std::error_code ec;
  std::filesystem::remove(tmp, ec);
  ASSERT_TRUE(loaded.has_value()) << loaded.error().Format();

  Kernel k2(*loaded);
  const auto r2 = k2.Run();
  ASSERT_TRUE(r2.has_value()) << r2.error().Format();
  EXPECT_EQ(r2->stdout_text, "a=1\nb=0\n");
}

TEST(InsideRuntimeTest, RefFixedArraysInBothDirections) {
  const std::string out = RunSv("inside_ref_fixed_both.sv", R"(
typedef int arr3_t[3];

module top;
  int mod_i[3];
  string mod_str[2];

  function automatic bit check_int_ref(ref int a[3], input int v);
    return v inside {a};
  endfunction

  function automatic bit check_str_ref(ref string s[2], input string v);
    return v inside {s};
  endfunction

  function automatic bit check_typedef_ref(ref arr3_t a, input int v);
    return v inside {a};
  endfunction

  initial begin
    int loc[3];
    loc[0] = 10;
    loc[1] = 20;
    loc[2] = 30;
    mod_i[0] = 100;
    mod_i[1] = 200;
    mod_i[2] = 300;
    mod_str[0] = "alpha";
    mod_str[1] = "beta";
    $display("%0d %0d %0d %0d %0d %0d",
             check_int_ref(loc, 20),
             check_int_ref(loc, 99),
             check_str_ref(mod_str, "beta"),
             check_str_ref(mod_str, "gamma"),
             check_typedef_ref(mod_i, 200),
             check_typedef_ref(mod_i, 999));
  end
endmodule
)");
  EXPECT_EQ(out, "1 0 1 0 1 0\n");
}

TEST(InsideRuntimeTest, ArrayMethodLocatorsIndexAndReal) {
  const std::string out = RunSv("inside_array_method_locators.sv", R"(
module top;
  initial begin
    automatic string str_arr[] = '{"a", "b", "c"};
    automatic real real_arr[] = '{0.5, 2.5, 4.0};
    $display("%0d %0d %0d %0d",
             1 inside {str_arr.find_index(x) with (x == "b")},
             0 inside {str_arr.find_index(x) with (x == "b")},
             2.5 inside {real_arr.find(x) with (x > 1.0)},
             0.5 inside {real_arr.find(x) with (x > 1.0)});
  end
endmodule
)");
  EXPECT_EQ(out, "1 0 1 0\n");
}

TEST(InsideRuntimeTest, DisjointClassesSameFieldNameNoFalseContainerExpansion) {
  const std::string out = RunSv("inside_disjoint_class_field.sv", R"(
class A;
  int data[];
  function new();
    data = '{99};
  endfunction
endclass

class B;
  int data;
  function new(int d);
    data = d;
  endfunction
endclass

module top;
  initial begin
    automatic A a = new();
    automatic B b = new(1);
    automatic B b_arr[] = '{b};
    $display("%0d %0d %0d",
             99 inside {a.data},
             99 inside {b_arr[0].data},
             1 inside {b_arr[0].data});
  end
endmodule
)");
  EXPECT_EQ(out, "1 0 1\n");
}

TEST(InsideRuntimeTest, CaseInsideSignedNoContextWidthPollutionAndUniqueParity) {
  const auto design = frontend::CompileString("case_inside_unique_signed.sv", R"(
module top;
  int mod_a[3];

  function automatic int classify_signed(ref int a[3], input logic signed [3:0] x);
    case (x) inside
      a:      return 1;
      [-2:0]: return 2;
      default: return 3;
    endcase
  endfunction

  function automatic int classify_unique_str(string s);
    string str_arr[] = '{"reg_a", "reg_b"};
    unique case (s) inside
      "foo":   return 10;
      str_arr: return 20;
    endcase
    return 0;
  endfunction

  initial begin
    mod_a[0] = 5;
    mod_a[1] = 6;
    mod_a[2] = 7;
    $display("%0d %0d %0d %0d",
             classify_signed(mod_a, -4'sd1),
             classify_signed(mod_a, 4'sd6),
             classify_unique_str("foo"),
             classify_unique_str("reg_b"));
  end
endmodule
)");
  ASSERT_TRUE(design.has_value()) << design.error().Format();
  Kernel k(*design);
  const auto res = k.Run();
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text, "2 1 10 20\n");
  EXPECT_EQ(res->assertions_failed, 0u);
  EXPECT_EQ(res->stdout_text.find("violation"), std::string::npos);
}

TEST(InsideRuntimeTest, PartialIndexed2DFixedArrayAndUnknownIndex) {
  const std::string out = RunSv("inside_partial_2d_fixed.sv", R"(
module top;
  int mat2d[2][2];

  initial begin
    automatic logic [1:0] unk_idx = 2'bxx;
    logic r_unk;
    mat2d[0][0] = 7;
    mat2d[0][1] = 8;
    mat2d[1][0] = 9;
    mat2d[1][1] = 10;
    r_unk = 8 inside {mat2d[unk_idx]};
    $display("%0d %0d %0d %0d %b",
             8 inside {mat2d[0]},
             0 inside {mat2d[0]},
             9 inside {mat2d[0]},
             9 inside {mat2d[1]},
             r_unk);
  end
endmodule
)");
  EXPECT_EQ(out, "1 0 0 1 x\n");
}

TEST(InsideRuntimeTest, NonClassParenlessSizeAndSingleEvalSideEffectReceiver) {
  const std::string out = RunSv("inside_nonclass_size_and_pop.sv", R"(
class Packet;
  int size = 99;
  int data = 42;
endclass

class RealBase;
  real rarr[];
endclass

class RealDerived extends RealBase;
endclass

module top;
  initial begin
    automatic Packet p = new();
    automatic int arr[] = '{10, 20, 30};
    automatic Packet pq[$];
    automatic Packet p1 = new();
    automatic Packet p2 = new();
    automatic RealDerived rd = new();
    int hit_size3;
    int hit_size99;
    int hit_pop1;
    int hit_real;
    p1.data = 42;
    p2.data = 77;
    pq.push_back(p1);
    pq.push_back(p2);
    hit_size3 = (3 inside {arr.size});
    hit_size99 = (99 inside {arr.size});
    // Must pop exactly once (`p1`), leaving `p2` in queue.
    hit_pop1 = (42 inside {pq.pop_front().data});
    rd.rarr = '{0.5, 2.5};
    hit_real = (2.5 inside {rd.rarr.find(x) with (x > 1.0)});
    $display("%0d %0d %0d %0d %0d",
             hit_size3, hit_size99, hit_pop1, pq.size(), hit_real);
  end
endmodule
)");
  EXPECT_EQ(out, "1 0 1 1 1\n");

  // Null handle returned from a side-effecting receiver must evaluate once and report null deref.
  const auto design = frontend::CompileString("inside_null_pop_once.sv", R"(
class Packet;
  int data = 42;
endclass

module top;
  int pop_calls = 0;
  function automatic Packet get_null_pkt();
    pop_calls++;
    $display("POP_CALL=%0d", pop_calls);
    return null;
  endfunction

  initial begin
    automatic int r = (42 inside {get_null_pkt().data});
    $display("UNREACHABLE=%0d", r);
  end
endmodule
)");
  ASSERT_TRUE(design.has_value()) << design.error().Format();
  Kernel k(*design);
  const auto res = k.Run();
  ASSERT_FALSE(res.has_value());
  EXPECT_NE(res.error().message.find("null class handle dereference"), std::string::npos)
      << res.error().Format();
  EXPECT_EQ(k.StdoutText(), "POP_CALL=1\n");
}

}  // namespace
}  // namespace svpp::sim
