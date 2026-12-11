// =============================================================================
// tests/sim/svpp_uvm12_compliance_test.cpp — IEEE 1800-2023 / UVM 1.2 Suite
// =============================================================================

#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

#include "svpp/frontend/lower.hpp"
#include "svpp/sim/kernel.hpp"

namespace {

[[nodiscard]] svpp::frontend::CompileResult CompileRaw(const std::string& src) {
  return svpp::frontend::CompileStringWithDiagnostics("uvm12_test.sv", src);
}

[[nodiscard]] svpp::frontend::CompileResult CompileWithUvm(const std::string& tb_src,
                                                           const std::string& tb_name) {
  const std::filesystem::path uvm_dir = std::filesystem::path(SVPP_SHARE_DIR) / "uvm";
  const auto tmp_dir = std::filesystem::temp_directory_path() / "svpp_uvm12_compliance";
  std::filesystem::create_directories(tmp_dir);
  const auto tb_path = tmp_dir / tb_name;
  {
    std::ofstream out(tb_path);
    out << tb_src;
  }

  svpp::frontend::CompileOptions opts;
  opts.features.enable_crv = true;
  opts.include_dirs.push_back(uvm_dir);
  opts.defines.emplace("UVM_HDL_NO_DPI", "1");
  opts.defines.emplace("UVM_REGEX_NO_DPI", "1");

  std::vector<std::filesystem::path> files;
  files.push_back(uvm_dir / "uvm_pkg.sv");
  files.push_back(tb_path);
  return svpp::frontend::CompileFilesWithDiagnostics(files, opts);
}

[[nodiscard]] std::string FormatErrors(const svpp::frontend::CompileResult& res) {
  std::ostringstream ss;
  for (const auto& d : res.diagnostics.Diagnostics()) {
    ss << d.message << " (line " << d.span.line << ", col " << d.span.column << ")\n";
  }
  return ss.str();
}

[[nodiscard]] uint64_t ReadU64(const svpp::ir::SimDesign& design, const svpp::sim::Kernel& kernel,
                               std::string_view name) {
  auto id = design.FindSignal(name);
  EXPECT_TRUE(id.has_value()) << "Missing signal: " << name;
  if (!id) {
    return 0;
  }
  auto val = kernel.State().ReadEffective(*id);
  EXPECT_TRUE(val.has_value()) << "Failed to read signal: " << name;
  return val ? val->ToU64().value_or(0) : 0;
}

TEST(SvppUvm12ComplianceTest, PureVirtualAndAbstractClasses) {
  // Positive: multi-level abstract hierarchy with concrete leaf implementing pure virtuals.
  constexpr const char* kGood = R"sv(
virtual class Shape;
  int scale;
  function new(int s = 1);
    scale = s;
  endfunction
  pure virtual function int area();
  pure virtual function int perimeter();
endclass

virtual class Polygon extends Shape;
  int sides;
  function new(int n, int s = 1);
    super.new(s);
    sides = n;
  endfunction
  virtual function int perimeter();
    return sides * scale;
  endfunction
endclass

class Rect extends Polygon;
  int w;
  int h;
  function new(int ww, int hh);
    super.new(4, 2);
    w = ww;
    h = hh;
  endfunction
  virtual function int area();
    return w * h * scale;
  endfunction
endclass

module top;
  int out_area;
  int out_perim;
  initial begin
    Shape s;
    Rect r;
    r = new(3, 5);
    s = r;
    out_area = s.area();
    out_perim = s.perimeter();
  end
endmodule
)sv";

  auto good = CompileRaw(kGood);
  ASSERT_TRUE(good.Ok()) << FormatErrors(good);
  svpp::sim::Kernel kernel(*good.design);
  auto run = kernel.Run();
  ASSERT_TRUE(run.has_value()) << run.error().Format();
  EXPECT_EQ(ReadU64(*good.design, kernel, "top.out_area"), 30u);
  EXPECT_EQ(ReadU64(*good.design, kernel, "top.out_perim"), 8u);

  // Negative 1: direct instantiation of virtual (abstract) class must fail compile.
  constexpr const char* kBadInst = R"sv(
virtual class AbstractBase;
  pure virtual function int f();
endclass
module top;
  initial begin
    AbstractBase b;
    b = new();
  end
endmodule
)sv";
  auto bad_inst = CompileRaw(kBadInst);
  EXPECT_FALSE(bad_inst.Ok());
  EXPECT_NE(FormatErrors(bad_inst).find("abstract"), std::string::npos);

  // Negative 2: concrete subclass failing to implement inherited pure virtual method.
  constexpr const char* kBadConcrete = R"sv(
virtual class AbstractBase;
  pure virtual function int must_impl();
endclass
virtual class AbstractMid extends AbstractBase;
endclass
class MissingImpl extends AbstractMid;
  int x;
endclass
module top;
  initial begin
    MissingImpl m;
    m = new();
  end
endmodule
)sv";
  auto bad_concrete = CompileRaw(kBadConcrete);
  EXPECT_FALSE(bad_concrete.Ok());
  EXPECT_NE(FormatErrors(bad_concrete).find("pure virtual"), std::string::npos);

  // Negative 3: pure virtual method in a non-virtual class.
  constexpr const char* kBadNonVirt = R"sv(
class NotVirtual;
  pure virtual function void illegal();
endclass
module top;
  int x;
endmodule
)sv";
  auto bad_non_virt = CompileRaw(kBadNonVirt);
  EXPECT_FALSE(bad_non_virt.Ok());
  EXPECT_NE(FormatErrors(bad_non_virt).find("virtual class"), std::string::npos);
}

TEST(SvppUvm12ComplianceTest, TypedefClassMutualRecursion) {
  constexpr const char* kSrc = R"sv(
typedef class PeerB;
typedef class ParamSeq;

class PeerA;
  PeerB partner;
  int a_val;
  function new(int v);
    a_val = v;
  endfunction
  function int sum_both();
    return a_val + partner.get_b();
  endfunction
endclass

class PeerB;
  PeerA owner;
  int b_val;
  function new(int v);
    b_val = v;
  endfunction
  function int get_b();
    return b_val;
  endfunction
  function int round_trip();
    return owner.a_val * 10 + b_val;
  endfunction
endclass

class ParamSeqr #(type T = int);
  ParamSeq #(T) active_seq;
  T last_item;
  function void submit(T v);
    last_item = v;
  endfunction
endclass

class ParamSeq #(type T = int);
  ParamSeqr #(T) seqr;
  function void send(T v);
    seqr.submit(v);
  endfunction
endclass

module top;
  int res_sum;
  int res_rt;
  int res_param;
  initial begin
    PeerA a;
    PeerB b;
    ParamSeqr #(int) sqr;
    ParamSeq #(int) seq;
    a = new(7);
    b = new(5);
    a.partner = b;
    b.owner = a;
    res_sum = a.sum_both();
    res_rt = b.round_trip();

    sqr = new();
    seq = new();
    sqr.active_seq = seq;
    seq.seqr = sqr;
    seq.send(99);
    res_param = sqr.last_item;
  end
endmodule
)sv";

  auto res = CompileRaw(kSrc);
  ASSERT_TRUE(res.Ok()) << FormatErrors(res);
  svpp::sim::Kernel kernel(*res.design);
  auto run = kernel.Run();
  ASSERT_TRUE(run.has_value()) << run.error().Format();
  EXPECT_EQ(ReadU64(*res.design, kernel, "top.res_sum"), 12u);
  EXPECT_EQ(ReadU64(*res.design, kernel, "top.res_rt"), 75u);
  EXPECT_EQ(ReadU64(*res.design, kernel, "top.res_param"), 99u);
}

TEST(SvppUvm12ComplianceTest, LocalAndProtectedVisibilityEnforcement) {
  // Positive: own-class local access + subclass protected access.
  constexpr const char* kGood = R"sv(
class Base;
  local int secret;
  protected int shared_val;
  static protected int s_prot = 7;

  function new(int s, int p);
    secret = s;
    shared_val = p;
  endfunction

  local function int double_secret();
    return secret * 2;
  endfunction

  protected function int read_shared();
    return shared_val + s_prot;
  endfunction

  function int expose();
    return double_secret();
  endfunction
endclass

class Derived extends Base;
  function new(int s, int p);
    super.new(s, p);
  endfunction
  function int compute();
    shared_val = shared_val + 3;
    return read_shared() + expose();
  endfunction
endclass

module top;
  int out_v;
  initial begin
    Derived d;
    d = new(10, 5);
    out_v = d.compute();
  end
endmodule
)sv";

  auto good = CompileRaw(kGood);
  ASSERT_TRUE(good.Ok()) << FormatErrors(good);
  svpp::sim::Kernel kernel(*good.design);
  auto run = kernel.Run();
  ASSERT_TRUE(run.has_value()) << run.error().Format();
  // shared_val = 5+3=8; read_shared = 8+7=15; expose = 10*2=20; total = 35
  EXPECT_EQ(ReadU64(*good.design, kernel, "top.out_v"), 35u);

  // Negative 1: external read of local field
  constexpr const char* kBadExtLocal = R"sv(
class A;
  local int x;
  function new(); x = 1; endfunction
endclass
module top;
  int y;
  initial begin
    A a;
    a = new();
    y = a.x;
  end
endmodule
)sv";
  auto bad1 = CompileRaw(kBadExtLocal);
  EXPECT_FALSE(bad1.Ok());
  EXPECT_NE(FormatErrors(bad1).find("local"), std::string::npos);

  // Negative 2: subclass accessing base local field
  constexpr const char* kBadSubLocalField = R"sv(
class A;
  local int x;
endclass
class B extends A;
  function int leak(); return x; endfunction
endclass
module top;
  int y;
endmodule
)sv";
  auto bad2 = CompileRaw(kBadSubLocalField);
  EXPECT_FALSE(bad2.Ok());
  EXPECT_NE(FormatErrors(bad2).find("local"), std::string::npos);

  // Negative 3: subclass calling base local method
  constexpr const char* kBadSubLocalMethod = R"sv(
class A;
  local function int hidden(); return 1; endfunction
endclass
class B extends A;
  function int leak(); return hidden(); endfunction
endclass
module top;
  int y;
endmodule
)sv";
  auto bad3 = CompileRaw(kBadSubLocalMethod);
  EXPECT_FALSE(bad3.Ok());
  EXPECT_NE(FormatErrors(bad3).find("local"), std::string::npos);

  // Negative 4: external write to protected field
  constexpr const char* kBadExtProt = R"sv(
class A;
  protected int p;
endclass
module top;
  initial begin
    A a;
    a = new();
    a.p = 42;
  end
endmodule
)sv";
  auto bad4 = CompileRaw(kBadExtProt);
  EXPECT_FALSE(bad4.Ok());
  EXPECT_NE(FormatErrors(bad4).find("protected"), std::string::npos);

  // Negative 5: unrelated class calling protected method
  constexpr const char* kBadUnrelProt = R"sv(
class A;
  protected function int helper(); return 9; endfunction
endclass
class Unrelated;
  function int poke(A a); return a.helper(); endfunction
endclass
module top;
  int y;
endmodule
)sv";
  auto bad5 = CompileRaw(kBadUnrelProt);
  EXPECT_FALSE(bad5.Ok());
  EXPECT_NE(FormatErrors(bad5).find("protected"), std::string::npos);
}

TEST(SvppUvm12ComplianceTest, DollarCastFunctionAndTaskPolymorphicChain) {
  constexpr const char* kGood = R"sv(
class Base;
  int tag;
  function new(int t); tag = t; endfunction
endclass
class Mid extends Base;
  int mid_v;
  function new(int t, int m); super.new(t); mid_v = m; endfunction
endclass
class Leaf extends Mid;
  int leaf_v;
  function new(int t, int m, int l); super.new(t, m); leaf_v = l; endfunction
endclass
class Sibling extends Base;
  int sib_v;
  function new(int t, int s); super.new(t); sib_v = s; endfunction
endclass

module top;
  int ok_up;
  int ok_down_mid;
  int ok_down_leaf;
  int fail_base_to_mid;
  int fail_sib_to_leaf;
  int kept_prev_leaf;
  int ok_null;
  int leaf_is_null;
  int task_cast_val;

  initial begin
    Base b;
    Mid m;
    Leaf l;
    Leaf l2;
    Sibling s;

    l = new(1, 20, 300);
    ok_up = $cast(b, l);
    ok_down_mid = $cast(m, b);
    ok_down_leaf = $cast(l2, b);

    // Task form of $cast on valid downcast succeeds cleanly.
    $cast(l2, m);
    task_cast_val = l2.leaf_v;

    // Invalid downcasts return 0 and preserve existing dst handle.
    b = new(9);
    fail_base_to_mid = $cast(m, b);
    s = new(2, 55);
    b = s;
    fail_sib_to_leaf = $cast(l2, b);
    kept_prev_leaf = l2.leaf_v;

    // Null casts cleanly to any class handle.
    b = null;
    ok_null = $cast(l2, b);
    leaf_is_null = (l2 == null) ? 1 : 0;
  end
endmodule
)sv";

  auto good = CompileRaw(kGood);
  ASSERT_TRUE(good.Ok()) << FormatErrors(good);
  svpp::sim::Kernel kernel(*good.design);
  auto run = kernel.Run();
  ASSERT_TRUE(run.has_value()) << run.error().Format();
  EXPECT_EQ(ReadU64(*good.design, kernel, "top.ok_up"), 1u);
  EXPECT_EQ(ReadU64(*good.design, kernel, "top.ok_down_mid"), 1u);
  EXPECT_EQ(ReadU64(*good.design, kernel, "top.ok_down_leaf"), 1u);
  EXPECT_EQ(ReadU64(*good.design, kernel, "top.fail_base_to_mid"), 0u);
  EXPECT_EQ(ReadU64(*good.design, kernel, "top.fail_sib_to_leaf"), 0u);
  EXPECT_EQ(ReadU64(*good.design, kernel, "top.kept_prev_leaf"), 300u);
  EXPECT_EQ(ReadU64(*good.design, kernel, "top.ok_null"), 1u);
  EXPECT_EQ(ReadU64(*good.design, kernel, "top.leaf_is_null"), 1u);
  EXPECT_EQ(ReadU64(*good.design, kernel, "top.task_cast_val"), 300u);

  // Task form of $cast on invalid downcast must emit a runtime error.
  constexpr const char* kBadTaskCast = R"sv(
class Base; int a; endclass
class Sub extends Base; int b; endclass
module top;
  initial begin
    Base b;
    Sub s;
    b = new();
    $cast(s, b);
  end
endmodule
)sv";
  auto bad = CompileRaw(kBadTaskCast);
  ASSERT_TRUE(bad.Ok()) << FormatErrors(bad);
  svpp::sim::Kernel bad_kernel(*bad.design);
  auto bad_run = bad_kernel.Run();
  EXPECT_FALSE(bad_run.has_value());
  EXPECT_EQ(bad_run.error().code, svpp::ErrorCode::kRuntime);
}

TEST(SvppUvm12ComplianceTest, PreprocessorUvm12MacroHardening) {
  constexpr const char* kSrc = R"sv(
`include "uvm_macros.svh"
import uvm_pkg::*;

`define VER_MAJOR 1
`define VER_MINOR 2
`define VER_STR `"UVM-```VER_MAJOR``.```VER_MINOR```"

`define MAKE_ADD(PREFIX, A=10, B=5) \
  // Comment with continuation inside macro \
  function int PREFIX``_calc(); \
    return (A) + (B); \
  endfunction

`define STR_ESCAPED(X) `"key=\`"X\`"`"
`define PAIR_SUM(P) ((P))

class my_pkt extends uvm_object;
  int addr;
  string tag;
  uvm_object child;

  `uvm_object_utils_begin(my_pkt)
    `uvm_field_int(addr, UVM_ALL_ON)
    `uvm_field_string(tag, UVM_ALL_ON)
    `uvm_field_object(child, UVM_ALL_ON)
  `uvm_object_utils_end

  function new(string name = "my_pkt");
    super.new(name);
    addr = 42;
    tag = "alpha";
    child = null;
  endfunction
endclass

module top;
  `MAKE_ADD(def_args)
  `MAKE_ADD(mid_default, 20, )
  `MAKE_ADD(explicit_args, 7, 8)

  int v_def;
  int v_mid;
  int v_exp;
  int ver_ok;
  int esc_ok;
  int fields_ok;
  int line_pos;
  int brace_sum;

  initial begin
    my_pkt p;
    string fs;
    string vs;
    string es;
    logic [7:0] cat_v;
    v_def = def_args_calc();
    v_mid = mid_default_calc();
    v_exp = explicit_args_calc();
    vs = `VER_STR;
    ver_ok = (vs == "UVM-1.2") ? 1 : 0;
    es = `STR_ESCAPED(foo);
    esc_ok = (es == "key=\"foo\"") ? 1 : 0;
    line_pos = `__LINE__;
    cat_v = `PAIR_SUM({4'hA, 4'h5});
    brace_sum = cat_v;

    p = my_pkt::type_id::create("pkt0");
    begin
      automatic my_pkt p2 = my_pkt::type_id::create("pkt1");
      p2.addr = 0;
      p2.tag = "other";
      p2.copy(p);
      fields_ok = (p2.addr == 42 && p2.tag == "alpha" && p2.compare(p) &&
                   p.get_type_name() == "my_pkt") ? 1 : 0;
    end
  end
endmodule
)sv";

  auto res = CompileWithUvm(kSrc, "uvm12_macro_test.sv");
  ASSERT_TRUE(res.Ok()) << FormatErrors(res);
  svpp::sim::Kernel kernel(*res.design);
  auto run = kernel.Run();
  ASSERT_TRUE(run.has_value()) << run.error().Format();
  EXPECT_EQ(ReadU64(*res.design, kernel, "top.v_def"), 15u);
  EXPECT_EQ(ReadU64(*res.design, kernel, "top.v_mid"), 25u);
  EXPECT_EQ(ReadU64(*res.design, kernel, "top.v_exp"), 15u);
  EXPECT_EQ(ReadU64(*res.design, kernel, "top.ver_ok"), 1u);
  EXPECT_EQ(ReadU64(*res.design, kernel, "top.esc_ok"), 1u);
  EXPECT_EQ(ReadU64(*res.design, kernel, "top.fields_ok"), 1u);
  EXPECT_GT(ReadU64(*res.design, kernel, "top.line_pos"), 0u);
  EXPECT_EQ(ReadU64(*res.design, kernel, "top.brace_sum"), 0xA5u);
}

TEST(SvppUvm12ComplianceTest, StringQueueAndAssocArrayBuiltins) {
  constexpr const char* kSrc = R"sv(
module top;
  int str_ok;
  int q_ok;
  int aa_str_ok;
  int aa_int_ok;

  function int test_queue_in_func();
    int lq[$];
    int a;
    int b;
    lq.push_back(20);
    lq.push_front(10);
    lq.insert(1, 15);
    lq.push_back(30);
    // lq = {10, 15, 20, 30}
    lq.delete(2);
    // lq = {10, 15, 30}
    a = lq.pop_front();
    b = lq.pop_back();
    return a * 100 + lq[0] * 10 + b + lq.size();
  endfunction

  initial begin
    // 1. String methods (§6.16)
    string s;
    string sub;
    string itoa_s;
    int c1;
    int c2;
    int ic1;
    int g0;
    int g_oob;
    s = "Hello_UVM";
    sub = s.substr(0, 4);
    itoa_s.itoa(-123);
    c1 = s.compare("Hello_UVM");
    c2 = s.compare("Zebra");
    ic1 = s.icompare("hello_uvm");
    g0 = s.getc(0);
    g_oob = s.getc(99);
    s.putc(0, "h");
    s.putc(6, 8'h75);  // 'u'
    s.putc(99, "X");   // OOB no-op

    str_ok = 0;
    if (s.len() == 9 && sub == "Hello" && s.substr(5, 2) == "" &&
        itoa_s == "-123" && itoa_s.atoi() == -123 &&
        "1_234".atoi() == 1234 && "DEAD_BEEF".atohex() == 32'hDEAD_BEEF &&
        "AbC".tolower() == "abc" && "AbC".toupper() == "ABC" &&
        c1 == 0 && c2 < 0 && ic1 == 0 &&
        g0 == 72 && g_oob == 0 && s == "hello_uVM") begin
      str_ok = 1;
    end

    // 2. Queue methods (§7.10) — process + function local queues
    begin
      int q[$];
      int pf;
      int pb;
      q.push_back(2);
      q.push_front(1);
      q.push_back(4);
      q.insert(2, 3);
      // q = {1, 2, 3, 4}
      pf = q.pop_front();
      pb = q.pop_back();
      // q = {2, 3}
      q.delete(0);
      // q = {3}
      q_ok = (pf == 1 && pb == 4 && q.size() == 1 && q[0] == 3) ? 1 : 0;
      q.delete();
      if (q.size() != 0 || test_queue_in_func() != 1181) begin
        q_ok = 0;
      end
    end

    // 3. Associative array with string keys (§7.9)
    begin
      int smap[string];
      string k;
      string fwd;
      string rev;
      smap["beta"] = 20;
      smap["alpha"] = 10;
      smap["gamma"] = 30;

      fwd = "";
      if (smap.first(k)) begin
        fwd = k;
        while (smap.next(k)) begin
          fwd = {fwd, ",", k};
        end
      end
      rev = "";
      if (smap.last(k)) begin
        rev = k;
        while (smap.prev(k)) begin
          rev = {rev, ",", k};
        end
      end
      aa_str_ok = (smap.num() == 3 && smap.size() == 3 &&
                   smap.exists("beta") == 1 && smap.exists("nope") == 0 &&
                   fwd == "alpha,beta,gamma" && rev == "gamma,beta,alpha") ? 1 : 0;
      smap.delete("beta");
      if (smap.size() != 2 || smap.exists("beta") != 0) begin
        aa_str_ok = 0;
      end
      smap.delete();
      if (smap.num() != 0 || smap.first(k) != 0) begin
        aa_str_ok = 0;
      end
    end

    // 4. Associative array with int keys (§7.9)
    begin
      int imap[int];
      int ik;
      int sum_fwd;
      int sum_rev;
      int first_k;
      int last_k;
      imap[30] = 3;
      imap[10] = 1;
      imap[20] = 2;

      sum_fwd = 0;
      if (imap.first(ik)) begin
        first_k = ik;
        sum_fwd = sum_fwd * 10 + imap[ik];
        while (imap.next(ik)) begin
          sum_fwd = sum_fwd * 10 + imap[ik];
        end
      end
      sum_rev = 0;
      if (imap.last(ik)) begin
        last_k = ik;
        sum_rev = sum_rev * 10 + imap[ik];
        while (imap.prev(ik)) begin
          sum_rev = sum_rev * 10 + imap[ik];
        end
      end
      aa_int_ok = (first_k == 10 && last_k == 30 && sum_fwd == 123 && sum_rev == 321 &&
                   imap.exists(20) == 1 && imap.num() == 3) ? 1 : 0;
      imap.delete(20);
      if (imap.size() != 2 || imap.exists(20) != 0) begin
        aa_int_ok = 0;
      end
    end
  end
endmodule
)sv";

  auto res = CompileRaw(kSrc);
  ASSERT_TRUE(res.Ok()) << FormatErrors(res);
  svpp::sim::Kernel kernel(*res.design);
  auto run = kernel.Run();
  ASSERT_TRUE(run.has_value()) << run.error().Format();
  EXPECT_EQ(ReadU64(*res.design, kernel, "top.str_ok"), 1u);
  EXPECT_EQ(ReadU64(*res.design, kernel, "top.q_ok"), 1u);
  EXPECT_EQ(ReadU64(*res.design, kernel, "top.aa_str_ok"), 1u);
  EXPECT_EQ(ReadU64(*res.design, kernel, "top.aa_int_ok"), 1u);
}

}  // namespace
