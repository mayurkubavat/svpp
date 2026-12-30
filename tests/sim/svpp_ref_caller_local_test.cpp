// =============================================================================
// tests/sim/svpp_ref_caller_local_test.cpp — IEEE 1800-2023 §13.5.2 `ref` Tests
// =============================================================================
// Verifies live `ref` and `const ref` parameter access to caller local
// variables, caller `this` fields, dynamic/associative array elements, packed
// slices, transitive `ref` chains, suspending tasks with `#delay`, and runtime
// `const ref` mutation defense-in-depth.
// =============================================================================

#include <gtest/gtest.h>

#include <filesystem>
#include <sstream>
#include <string>
#include <string_view>

#include "svpp/frontend/lower.hpp"
#include "svpp/sim/ir_cache_codegen.hpp"
#include "svpp/sim/kernel.hpp"

namespace {

[[nodiscard]] std::string FormatDiagnostics(const svpp::frontend::CompileResult& res) {
  std::ostringstream ss;
  for (const auto& d : res.diagnostics.Diagnostics()) {
    ss << d.message << " (line " << d.span.line << ", col " << d.span.column << ")\n";
  }
  return ss.str();
}

[[nodiscard]] std::string RunSv(std::string_view src, uint64_t max_time = 10000) {
  const auto comp =
      svpp::frontend::CompileStringWithDiagnostics("ref_caller_local.sv", std::string(src));
  EXPECT_TRUE(comp.Ok() && comp.design.has_value()) << FormatDiagnostics(comp);
  if (!comp.Ok() || !comp.design.has_value()) {
    return {};
  }
  svpp::sim::RunOptions opts;
  opts.max_time = max_time;
  svpp::sim::Kernel kernel(*comp.design, opts);
  const auto res = kernel.Run();
  EXPECT_TRUE(res.has_value()) << (res.has_value() ? "" : res.error().message);
  return res.has_value() ? res->stdout_text : std::string{};
}

TEST(SvppRefCallerLocalTest, CollidingSlotTypesRefAndConstRef) {
  constexpr const char* kSrc = R"sv(
module automatic top;
  typedef struct packed {
    logic [7:0] hi;
    logic [7:0] lo;
  } pkt_t;

  class Box;
    int val;
    function new(int v);
      val = v;
    endfunction
    function int get_val();
      return val;
    endfunction
  endclass

  // Callee intentionally declares scalar ints in early slots so every `ref`
  // parameter's caller slot index collides with a differently typed callee slot.
  function automatic int read_const_refs(
      int pad0, int pad1, int pad2, int pad3, int pad4,
      const ref string s,
      const ref Box b,
      const ref int q[$],
      const ref real r,
      const ref pkt_t p);
    int sum = s.len() + b.get_val() + q.size() + q[0] + int'(r * 10.0) + int'(p.hi) + int'(p.lo);
    $display("CONST:%s:%0d:%0d:%.1f:%02x:%02x", s, b.get_val(), q.size(), r, p.hi, p.lo);
    return sum;
  endfunction

  function automatic void mutate_refs(
      int pad0, int pad1, int pad2, int pad3, int pad4,
      ref string s,
      ref Box b,
      ref int q[$],
      ref real r,
      ref pkt_t p);
    Box replacement;
    $display("BEFORE:%s:%0d:%0d:%.1f:%02x:%02x", s, b.get_val(), q.size(), r, p.hi, p.lo);
    s = {s, "_ok"};
    replacement = new(b.get_val() + 50);
    b = replacement;
    q.push_back(77);
    r = r + 1.5;
    p.hi = 8'hAB;
    p.lo = 8'hCD;
  endfunction

  initial begin
    // Caller slots 0..4 hold string, Box, queue, real, packed struct.
    string my_s = "hi";
    Box my_b = new(25);
    int my_q[$] = '{10, 20};
    real my_r = 2.5;
    pkt_t my_p = '{hi: 8'h12, lo: 8'h34};
    int csum;

    csum = read_const_refs(1, 2, 3, 4, 5, my_s, my_b, my_q, my_r, my_p);
    $display("CSUM:%0d", csum);

    mutate_refs(9, 8, 7, 6, 5, my_s, my_b, my_q, my_r, my_p);
    $display("AFTER:%s:%0d:%0d:%0d:%.1f:%02x:%02x",
             my_s, my_b.get_val(), my_q.size(), my_q[2], my_r, my_p.hi, my_p.lo);
  end
endmodule
)sv";
  const std::string out = RunSv(kSrc);
  EXPECT_NE(out.find("CONST:hi:25:2:2.5:12:34\n"), std::string::npos) << out;
  // 2 + 25 + 2 + 10 + 25 + 18 + 52 = 134
  EXPECT_NE(out.find("CSUM:134\n"), std::string::npos) << out;
  EXPECT_NE(out.find("BEFORE:hi:25:2:2.5:12:34\n"), std::string::npos) << out;
  EXPECT_NE(out.find("AFTER:hi_ok:75:3:77:4.0:ab:cd\n"), std::string::npos) << out;
}

TEST(SvppRefCallerLocalTest, CrossObjectMethodCallPreservesCallerThis) {
  constexpr const char* kSrc = R"sv(
module automatic top;
  class Callee;
    int field;
    int idx;
    int arr[4];
    logic [31:0] word;
    static int sfield = 1000;

    function new();
      field = 999;
      idx = 0;
      arr[0] = 900; arr[1] = 901; arr[2] = 902; arr[3] = 903;
      word = 32'hDEAD_BEEF;
    endfunction

    function int bump_and_read(ref int x);
      int old_x = x;
      x = x + this.field;
      return old_x;
    endfunction

    function void bump_void(ref int x);
      x = x + 7;
    endfunction

    function int read_const(const ref int x);
      return x + this.field;
    endfunction

    function void mutate_byte(ref logic [7:0] b);
      b = b ^ 8'hFF;
    endfunction

    task automatic delayed_bump(ref int x);
      int snap = x;
      #10;
      x = snap + this.field;
    endtask
  endclass

  class Caller;
    int field;
    int idx;
    int arr[4];
    logic [31:0] word;
    static int sfield = 55;

    function new();
      field = 10;
      idx = 2;
      arr[0] = 100; arr[1] = 200; arr[2] = 300; arr[3] = 400;
      word = 32'h1122_3344;
    endfunction

    function void run_funcs(Callee c);
      int prev = c.bump_and_read(this.field);
      int cr = c.read_const(this.arr[this.idx]);
      c.bump_void(this.arr[this.idx]);
      c.mutate_byte(this.word[15:8]);
      c.bump_void(this.sfield);
      $display("FUNC:prev=%0d:field=%0d:cr=%0d:arr2=%0d:word=%08x:sfield=%0d:cfield=%0d",
               prev, this.field, cr, this.arr[2], this.word, this.sfield, c.field);
    endfunction

    task automatic run_task(Callee c);
      c.delayed_bump(this.arr[this.idx]);
      $display("TASK:arr2=%0d:carr0=%0d:t=%0t", this.arr[2], c.arr[0], $time);
    endtask
  endclass

  initial begin
    Callee c = new();
    Caller u = new();
    u.run_funcs(c);
    u.run_task(c);
  end
endmodule
)sv";
  const std::string out = RunSv(kSrc);
  // prev=10, field=10+999=1009, cr=300+999=1299, arr2=300+7=307, word=1122cc44, sfield=62
  EXPECT_NE(
      out.find("FUNC:prev=10:field=1009:cr=1299:arr2=307:word=1122cc44:sfield=62:cfield=999\n"),
      std::string::npos)
      << out;
  // arr2 = 307 + 999 = 1306 at t=10
  EXPECT_NE(out.find("TASK:arr2=1306:carr0=900:t=10\n"), std::string::npos) << out;
}

TEST(SvppRefCallerLocalTest, TransitiveRefAndChainedReferentExpressions) {
  constexpr const char* kSrc = R"sv(
module automatic top;
  class Node;
    int v;
    function new(int x);
      v = x;
    endfunction
  endclass

  function automatic void leaf_mut_str(int pad, ref string s);
    s = {s, "_leaf"};
  endfunction

  function automatic void mid_mut_str(int pad0, int pad1, ref string s);
    leaf_mut_str(0, s);
  endfunction

  function automatic int leaf_const_read(int pad, const ref string s, const ref real r);
    $display("LEAF_CONST:%s:%.2f", s, r);
    return s.len();
  endfunction

  function automatic int mid_const_forward(ref string s, ref real r);
    return leaf_const_read(0, s, r);
  endfunction

  function automatic void leaf_inc(int pad, ref int x);
    x = x + 100;
  endfunction

  function automatic void mid_obj_field(int pad, ref Node n);
    leaf_inc(0, n.v);
  endfunction

  function automatic void mid_da_elem(int pad, ref int da[], ref int idx);
    leaf_inc(0, da[idx]);
  endfunction

  function automatic void leaf_xor_byte(ref logic [7:0] b);
    b = b ^ 8'h5A;
  endfunction

  function automatic void mid_slice(ref logic [31:0] word, ref int bit_lo);
    leaf_xor_byte(word[bit_lo +: 8]);
  endfunction

  initial begin
    string name = "root";
    real ratio = 3.25;
    Node nd = new(40);
    int da[] = new[3];
    int idx = 1;
    logic [31:0] w = 32'h00FF_0000;
    int lo = 16;
    int len;

    da[0] = 1; da[1] = 2; da[2] = 3;

    mid_mut_str(1, 2, name);
    len = mid_const_forward(name, ratio);
    mid_obj_field(0, nd);
    mid_da_elem(0, da, idx);
    mid_slice(w, lo);

    $display("DONE:%s:%0d:%0d:%0d:%08x", name, len, nd.v, da[1], w);
  end
endmodule
)sv";
  const std::string out = RunSv(kSrc);
  EXPECT_NE(out.find("LEAF_CONST:root_leaf:3.25\n"), std::string::npos) << out;
  EXPECT_NE(out.find("DONE:root_leaf:9:140:102:00a50000\n"), std::string::npos) << out;
}

TEST(SvppRefCallerLocalTest, DynamicAndAssocArrayElementRefs) {
  constexpr const char* kSrc = R"sv(
module automatic top;
  class Item;
    int tag;
    function new(int t);
      tag = t;
    endfunction
    function int get_tag();
      return tag;
    endfunction
  endclass

  function automatic void update_int(int pad, ref int x);
    x = x * 3 + 1;
  endfunction

  function automatic void update_str(int pad, ref string s);
    s = {s, "!"};
  endfunction

  function automatic void set_real(int pad, ref real r, input real v);
    r = v;
  endfunction

  function automatic void update_real(int pad, ref real r);
    r = r + 0.5;
  endfunction

  function automatic int read_item_tag(int pad, const ref Item it);
    return it.get_tag();
  endfunction

  function automatic void flip_byte(ref logic [7:0] b);
    b = ~b;
  endfunction

  initial begin
    int da[] = new[3];
    string sda[] = new[2];
    real rda[] = new[2];
    Item ida[] = new[2];
    logic [31:0] wda[] = new[2];

    int aa_i[int];
    string aa_s[string];
    real aa_r[string];
    logic [31:0] aa_w[string];

    int tag0;
    da[0] = 5; da[1] = 10; da[2] = 15;
    sda[0] = "alpha"; sda[1] = "beta";
    set_real(0, rda[0], 1.25);
    ida[0] = new(314); ida[1] = new(271);
    wda[0] = 32'h0000_0F00; wda[1] = 32'h0;

    aa_i[42] = 7;
    aa_s["k"] = "hello";
    set_real(0, aa_r["pi"], 3.0);
    aa_w["reg"] = 32'h1234_5678;

    update_int(0, da[1]);
    update_str(0, sda[1]);
    update_real(0, rda[0]);
    tag0 = read_item_tag(0, ida[0]);
    flip_byte(wda[0][15:8]);

    update_int(0, aa_i[42]);
    update_str(0, aa_s["k"]);
    update_real(0, aa_r["pi"]);
    flip_byte(aa_w["reg"][7:0]);

    $display("DA:%0d:%s:%.2f:%0d:%08x", da[1], sda[1], rda[0], tag0, wda[0]);
    $display("AA:%0d:%s:%.1f:%08x", aa_i[42], aa_s["k"], aa_r["pi"], aa_w["reg"]);
  end
endmodule
)sv";
  const std::string out = RunSv(kSrc);
  EXPECT_NE(out.find("DA:31:beta!:1.75:314:0000f000\n"), std::string::npos) << out;
  EXPECT_NE(out.find("AA:22:hello!:3.5:12345687\n"), std::string::npos) << out;
}

TEST(SvppRefCallerLocalTest, SuspendingTaskRefAcrossDelaysAndNesting) {
  constexpr const char* kSrc = R"sv(
module automatic top;
  class Holder;
    int score;
    function new(int s);
      score = s;
    endfunction
    function int get_score();
      return score;
    endfunction
  endclass

  task automatic leaf_task(int pad0, int pad1, ref string s, ref real r, ref Holder h, ref int q[$]);
    $display("T_LEAF_PRE:%s:%.1f:%0d:%0d:t=%0t", s, r, h.get_score(), q.size(), $time);
    #5;
    s = {s, "_t2"};
    r = r + 2.0;
    h = new(h.get_score() + 20);
    q.push_back(200);
    $display("T_LEAF_POST:%s:%.1f:%0d:%0d:t=%0t", s, r, h.get_score(), q.size(), $time);
  endtask

  task automatic mid_task(int pad0, ref string s, ref real r, ref Holder h, ref int q[$]);
    #5;
    s = {s, "_t1"};
    r = r + 1.0;
    q.push_back(100);
    leaf_task(1, 2, s, r, h, q);
  endtask

  initial begin
    string label = "init";
    real val = 1.5;
    Holder box = new(5);
    int items[$] = '{1};

    mid_task(99, label, val, box, items);
    $display("T_DONE:%s:%.1f:%0d:%0d:%0d:%0d:t=%0t",
             label, val, box.get_score(), items.size(), items[1], items[2], $time);
  end
endmodule
)sv";
  const std::string out = RunSv(kSrc);
  EXPECT_NE(out.find("T_LEAF_PRE:init_t1:2.5:5:2:t=5\n"), std::string::npos) << out;
  EXPECT_NE(out.find("T_LEAF_POST:init_t1_t2:4.5:25:3:t=10\n"), std::string::npos) << out;
  EXPECT_NE(out.find("T_DONE:init_t1_t2:4.5:25:3:100:200:t=10\n"), std::string::npos) << out;
}

TEST(SvppRefCallerLocalTest, RuntimeConstRefWriteGuardDefenseInDepth) {
  // Compile a valid mutable `ref` program, then mark the IR parameter `is_const = true`
  // to directly verify `WriteRefBinding`'s runtime defense-in-depth guard refuses mutation
  // both directly and across transitive `ref` forwarding.
  constexpr const char* kSrc = R"sv(
module automatic top;
  function automatic void leaf_write(ref int y);
    y = 999;
  endfunction

  function automatic void mid_forward(ref int x);
    leaf_write(x);
  endfunction

  function automatic void direct_write(ref int x);
    x = 777;
  endfunction

  initial begin
    int a = 42;
    int b = 84;
    direct_write(a);
    mid_forward(b);
    $display("GUARD:a=%0d:b=%0d", a, b);
  end
endmodule
)sv";
  auto comp = svpp::frontend::CompileStringWithDiagnostics("const_ref_guard.sv", std::string(kSrc));
  ASSERT_TRUE(comp.Ok() && comp.design.has_value()) << FormatDiagnostics(comp);

  bool marked_direct = false;
  bool marked_mid = false;
  for (auto& sub : comp.design->subprograms) {
    if (sub.full_path.ends_with(".direct_write") && !sub.args.empty()) {
      sub.args[0].is_const = true;
      marked_direct = true;
    } else if (sub.full_path.ends_with(".mid_forward") && !sub.args.empty()) {
      sub.args[0].is_const = true;
      marked_mid = true;
    }
  }
  ASSERT_TRUE(marked_direct);
  ASSERT_TRUE(marked_mid);

  svpp::sim::Kernel kernel(*comp.design);
  const auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().message;
  EXPECT_NE(res->stdout_text.find("GUARD:a=42:b=84\n"), std::string::npos) << res->stdout_text;
}

TEST(SvppRefCallerLocalTest, CompileTimeRejectsDirectWriteToConstRef) {
  constexpr const char* kBadSrc = R"sv(
module automatic top;
  function automatic void bad_write(const ref int x);
    x = 123;
  endfunction
  initial begin
    int v = 1;
    bad_write(v);
  end
endmodule
)sv";
  const auto comp =
      svpp::frontend::CompileStringWithDiagnostics("const_ref_bad.sv", std::string(kBadSrc));
  EXPECT_FALSE(comp.Ok());
}

TEST(SvppRefCallerLocalTest, SuspendingTaskChainedReferentAndVifSignalRef) {
  constexpr const char* kSrc = R"sv(
interface bus_if;
  logic [31:0] data;
  string tag;
endinterface

module automatic top;
  bus_if u_if();

  class Wrap;
    int count;
    function new(int c);
      count = c;
    endfunction
  endclass

  task automatic leaf_bump(int pad0, ref int x);
    int snap = x;
    #5;
    x = snap + 11;
  endtask

  task automatic mid_bump(int pad0, int pad1, ref Wrap w);
    #5;
    leaf_bump(0, w.count);
  endtask

  function automatic void mutate_vif_slice(int pad, ref logic [7:0] b, ref string s);
    b = b + 8'h10;
    s = {s, "_vif"};
  endfunction

  initial begin
    Wrap wr = new(30);
    virtual bus_if vif = u_if;
    vif.data = 32'h0000_2200;
    vif.tag = "bus";

    mid_bump(1, 2, wr);
    mutate_vif_slice(0, vif.data[15:8], vif.tag);
    $display("VIF_TASK:count=%0d:data=%08x:tag=%s:t=%0t", wr.count, u_if.data, u_if.tag, $time);
  end
endmodule
)sv";
  const std::string out = RunSv(kSrc);
  EXPECT_NE(out.find("VIF_TASK:count=41:data=00003200:tag=bus_vif:t=10\n"), std::string::npos)
      << out;
}

TEST(SvppRefCallerLocalTest, ForkJoinNoneInsideRefFunctionReallocatesProcs) {
  constexpr const char* kSrc = R"sv(
module automatic top;
  int child_sum = 0;

  function automatic int fork_and_bump(int pad, ref int x, ref string s, output int out_v);
    for (int i = 0; i < 64; i++) begin
      automatic int k = i;
      fork
        begin
          #1;
          child_sum = child_sum + 1;
          if (k < 0) begin
            $display("unreachable");
          end
        end
      join_none
    end
    x = x + 100;
    s = {s, "_forked"};
    out_v = x * 2;
    return x;
  endfunction

  initial begin
    int v = 23;
    string label = "live";
    int out_copy = 0;
    int ret = fork_and_bump(0, v, label, out_copy);
    #5;
    $display("FORK_REF:ret=%0d:v=%0d:out=%0d:s=%s:children=%0d",
             ret, v, out_copy, label, child_sum);
  end
endmodule
)sv";
  const std::string out = RunSv(kSrc);
  EXPECT_NE(out.find("FORK_REF:ret=123:v=123:out=246:s=live_forked:children=64\n"),
            std::string::npos)
      << out;
}

TEST(SvppRefCallerLocalTest, RuntimeConstRefContainerAndMethodGuards) {
  // Compile with mutable `ref` params, then flip `is_const = true` on the IR to
  // verify defense-in-depth guards block indexed writes, fixed-array writes,
  // queue-element `ref` forwarding, and mutating container methods while still
  // allowing read-only queries (`first`, `size`).
  constexpr const char* kSrc = R"sv(
module automatic top;
  int farr[4];

  function automatic void leaf_mut_elem(ref int e);
    e = 777;
  endfunction

  function automatic void mutate_fixed(ref int arr[4]);
    arr[1] = 999;
    arr.reverse();
    arr.rsort();
  endfunction

  function automatic void mutate_da(ref int da[]);
    da[0] = 999;
    da.reverse();
    da.rsort();
    da.delete();
  endfunction

  function automatic int mutate_aa(ref int aa[string]);
    string k;
    int ok = aa.first(k);
    aa["a"] = 999;
    aa.delete("a");
    return ok;
  endfunction

  function automatic int mutate_q(ref int q[$]);
    int popped;
    q[0] = 999;
    q.reverse();
    q.rsort();
    q.push_back(888);
    leaf_mut_elem(q[0]);
    popped = q.pop_front();
    return popped;
  endfunction

  task automatic task_mutate_containers(ref int q[$], ref int da[], ref int aa[string]);
    q.push_back(555);
    da.delete();
    aa.delete("a");
  endtask

  initial begin
    int da[] = new[2];
    int aa[string];
    int q[$] = '{11, 22};
    int aa_ok;
    int q_pop;

    farr[0] = 1; farr[1] = 2; farr[2] = 3; farr[3] = 4;
    da[0] = 10; da[1] = 20;
    aa["a"] = 30;

    mutate_fixed(farr);
    mutate_da(da);
    aa_ok = mutate_aa(aa);
    q_pop = mutate_q(q);
    task_mutate_containers(q, da, aa);

    $display("CGUARD:farr1=%0d:da_sz=%0d:da0=%0d:aa_ok=%0d:aa_sz=%0d:aa_a=%0d:q_sz=%0d:q0=%0d:q1=%0d:pop=%0d",
             farr[1], da.size(), da[0], aa_ok, aa.num(), aa["a"], q.size(), q[0], q[1], q_pop);
  end
endmodule
)sv";
  auto comp =
      svpp::frontend::CompileStringWithDiagnostics("const_ref_containers.sv", std::string(kSrc));
  ASSERT_TRUE(comp.Ok() && comp.design.has_value()) << FormatDiagnostics(comp);

  int marked_subs = 0;
  for (auto& sub : comp.design->subprograms) {
    if (sub.full_path.ends_with(".mutate_fixed") || sub.full_path.ends_with(".mutate_da") ||
        sub.full_path.ends_with(".mutate_aa") || sub.full_path.ends_with(".mutate_q") ||
        sub.full_path.ends_with(".task_mutate_containers")) {
      for (auto& arg : sub.args) {
        if (arg.dir == svpp::ir::ArgDir::kRef) {
          arg.is_const = true;
        }
      }
      ++marked_subs;
    }
  }
  ASSERT_EQ(marked_subs, 5);

  svpp::sim::Kernel kernel(*comp.design);
  const auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().message;
  EXPECT_NE(res->stdout_text.find(
                "CGUARD:farr1=2:da_sz=2:da0=10:aa_ok=1:aa_sz=1:aa_a=30:q_sz=2:q0=11:q1=22:pop=0\n"),
            std::string::npos)
      << res->stdout_text;
}

TEST(SvppRefCallerLocalTest, FixedArrayRefOfRealPreservesRealSemantics) {
  constexpr const char* kSrc = R"sv(
module automatic top;
  real rarr[4];

  function automatic real read_real(const ref real r);
    return r;
  endfunction

  function automatic real direct_read_plus(const ref real a[4]);
    return a[2] + 0.5;
  endfunction

  function automatic void leaf_add(int pad, ref real r);
    r = r + 0.5;
    $display("LEAF_REAL:%.2f", r);
  endfunction

  function automatic void mid_fixed(int pad, ref real a[4]);
    real pre_direct = a[2] + 0.5;
    $display("DIRECT_PRE:%.2f", pre_direct);
    leaf_add(0, a[2]);
  endfunction

  initial begin
    real v1;
    real v2;
    real v3;
    rarr[0] = 1.25;
    rarr[1] = 2.50;
    rarr[2] = 3.75;
    rarr[3] = 4.50;
    mid_fixed(0, rarr);
    v1 = read_real(rarr[1]);
    v2 = read_real(rarr[2]);
    v3 = direct_read_plus(rarr);
    $display("FIXED_REAL:%.2f:%.2f:%.2f", v1, v2, v3);
  end
endmodule
)sv";
  const std::string out = RunSv(kSrc);
  EXPECT_NE(out.find("DIRECT_PRE:4.25\n"), std::string::npos) << out;
  EXPECT_NE(out.find("LEAF_REAL:4.25\n"), std::string::npos) << out;
  EXPECT_NE(out.find("FIXED_REAL:2.50:4.25:4.75\n"), std::string::npos) << out;
}

TEST(SvppRefCallerLocalTest, DeletedQueueElementRefDoesNotAliasShiftedElement) {
  // IEEE 1800-2023 §13.5.2 / §7.10.3: Removing a queue element passed by `ref`
  // detaches the reference into retained storage (retaining its last value and
  // isolating subsequent writes from the live queue) without aliasing shifted
  // elements; references to surviving elements follow the shift.
  constexpr const char* kSrc = R"sv(
module automatic top;
  int q[$];
  int q2[$];

  task automatic watch_deleted(ref int x, input string tag);
    int before_del = x;
    int after_del;
    int after_write;
    #10;
    after_del = x;
    x = 999;
    after_write = x;
    $display("%s:before=%0d:after=%0d:written=%0d", tag, before_del, after_del, after_write);
  endtask

  task automatic watch_shifted(ref int x);
    int before_shift = x;
    #10;
    x = x + 1;
    $display("QSHIFT:before=%0d:after=%0d", before_shift, x);
  endtask

  initial begin
    q = '{111, 222, 333};
    q2 = '{444, 555};
    fork
      watch_deleted(q[0], "QPOP");
      watch_shifted(q[1]);
      watch_deleted(q2[0], "QCLR");
      begin
        #5;
        void'(q.pop_front());
        q2.delete();
      end
    join
    $display("QLIVE:q0=%0d:q1=%0d:qsz=%0d:q2sz=%0d", q[0], q[1], q.size(), q2.size());
  end
endmodule
)sv";
  const std::string out = RunSv(kSrc);
  EXPECT_NE(out.find("QPOP:before=111:after=111:written=999\n"), std::string::npos) << out;
  EXPECT_NE(out.find("QSHIFT:before=222:after=223\n"), std::string::npos) << out;
  EXPECT_NE(out.find("QCLR:before=444:after=444:written=999\n"), std::string::npos) << out;
  EXPECT_NE(out.find("QLIVE:q0=223:q1=333:qsz=2:q2sz=0\n"), std::string::npos) << out;
}

TEST(SvppRefCallerLocalTest, LocalRealDynamicAssocQueueDirectAssignAndRef) {
  constexpr const char* kSrc = R"sv(
module automatic top;
  real mda[];
  real maa[string];
  real mq[$];

  function automatic void bump_real_da(int pad, ref real a[]);
    a[0] = a[0] + 0.5;
    a[2] = 9.125;
  endfunction

  function automatic void bump_real_aa(int pad, ref real m[string]);
    m["k"] = m["k"] + 1.25;
    m["added"] = 7.75;
  endfunction

  function automatic void bump_real_q(int pad, ref real q[$]);
    q[0] = q[0] + 0.125;
    q.push_back(8.5);
  endfunction

  function automatic void bump_real_elem(int pad, ref real r);
    r = r * 2.0;
  endfunction

  function automatic real read_const_real(int pad, const ref real r);
    return r + 0.25;
  endfunction

  initial begin
    real rda[] = new[3];
    real raa[string];
    real rq[$];
    real da_sum;
    real aa_sum;
    real q_sum;
    real cr_da;
    real cr_aa;
    real cr_q;

    // Direct element writes on procedural local real dynamic, assoc, and queue containers.
    rda[0] = 1.25;
    rda[1] = -2.75;
    rda[2] = 0.5;

    raa["k"] = 3.5;
    raa["neg"] = -0.25;

    rq = '{0.25, 1.5};
    rq[0] = 4.625;
    rq[1] = rq[1] + 0.75;

    da_sum = rda[0] + rda[1] + rda[2];
    aa_sum = raa["k"] + raa["neg"];
    q_sum = rq[0] + rq[1];
    $display("PRE:da=%.3f,%.3f,%.3f,sum=%.3f", rda[0], rda[1], rda[2], da_sum);
    $display("PRE:aa=%.3f,%.3f,sum=%.3f", raa["k"], raa["neg"], aa_sum);
    $display("PRE:q=%.3f,%.3f,sum=%.3f", rq[0], rq[1], q_sum);

    // Mutate containers and individual elements via `ref` and read via `const ref`.
    bump_real_da(0, rda);
    bump_real_elem(0, rda[1]);
    cr_da = read_const_real(0, rda[0]);

    bump_real_aa(0, raa);
    bump_real_elem(0, raa["neg"]);
    cr_aa = read_const_real(0, raa["k"]);

    bump_real_q(0, rq);
    bump_real_elem(0, rq[1]);
    cr_q = read_const_real(0, rq[0]);

    $display("POST:da=%.3f,%.3f,%.3f,cr=%.3f", rda[0], rda[1], rda[2], cr_da);
    $display("POST:aa=%.3f,%.3f,%.3f,cr=%.3f", raa["k"], raa["neg"], raa["added"], cr_aa);
    $display("POST:q=%0d:%.3f,%.3f,%.3f,cr=%.3f", rq.size(), rq[0], rq[1], rq[2], cr_q);

    // Direct element writes on module-scope real dynamic, assoc, and queue containers.
    mda = new[2];
    mda[0] = 2.125;
    mda[1] = 6.375;
    maa["m"] = 5.625;
    mq = '{1.0, 2.0};
    mq[0] = 3.875;
    $display("MOD:da=%.3f,%.3f:aa=%.3f:q=%.3f,%.3f", mda[0], mda[1], maa["m"], mq[0], mq[1]);
  end
endmodule
)sv";
  const std::string out = RunSv(kSrc);
  EXPECT_NE(out.find("PRE:da=1.250,-2.750,0.500,sum=-1.000\n"), std::string::npos) << out;
  EXPECT_NE(out.find("PRE:aa=3.500,-0.250,sum=3.250\n"), std::string::npos) << out;
  EXPECT_NE(out.find("PRE:q=4.625,2.250,sum=6.875\n"), std::string::npos) << out;
  EXPECT_NE(out.find("POST:da=1.750,-5.500,9.125,cr=2.000\n"), std::string::npos) << out;
  EXPECT_NE(out.find("POST:aa=4.750,-0.500,7.750,cr=5.000\n"), std::string::npos) << out;
  EXPECT_NE(out.find("POST:q=3:4.750,4.500,8.500,cr=5.000\n"), std::string::npos) << out;
  EXPECT_NE(out.find("MOD:da=2.125,6.375:aa=5.625:q=3.875,2.000\n"), std::string::npos) << out;
}

TEST(SvppRefCallerLocalTest, DefaultArgCalleeContextAndIrCacheRoundTrip) {
  constexpr const char* kSrc = R"sv(
package def_ctx_pkg;
  int g = 100;
  function automatic int pkg_def(int a = g);
    return a;
  endfunction
endpackage

class CalleeC;
  static int def_m = 11;
  int m;
  int acc = 0;
  function new(int v = def_m);
    m = v;
  endfunction
  function int get_m(int x = m);
    return x;
  endfunction
  function void add_void(int x = m);
    acc = acc + x;
  endfunction
  task automatic add_task(int x = m);
    #1;
    acc = acc + x;
  endtask
endclass

class CallerC;
  int m;
  function new(int v);
    m = v;
  endfunction
  function int invoke_fn(CalleeC c);
    return c.get_m();
  endfunction
  function void invoke_void(CalleeC c);
    c.add_void();
  endfunction
  task automatic invoke_task(CalleeC c);
    c.add_task;
  endtask
endclass

module top;
  int g = 999;
  initial begin
    automatic CalleeC c_def = new();
    automatic CalleeC c = new(42);
    automatic CallerC cal = new(77);
    automatic int r1 = def_ctx_pkg::pkg_def();
    automatic int r2 = c.get_m();
    automatic int r3 = cal.invoke_fn(c);
    cal.invoke_void(c);
    cal.invoke_task(c);
    $display("DEF:%0d:%0d:%0d:%0d:%0d", c_def.m, r1, r2, r3, c.acc);
    $finish;
  end
endmodule
)sv";
  const auto comp =
      svpp::frontend::CompileStringWithDiagnostics("default_arg_ctx.sv", std::string(kSrc));
  ASSERT_TRUE(comp.Ok() && comp.design.has_value()) << FormatDiagnostics(comp);

  auto run_design = [](const svpp::ir::SimDesign& d) {
    svpp::sim::RunOptions opts;
    opts.max_time = 10000;
    svpp::sim::Kernel kernel(d, opts);
    const auto res = kernel.Run();
    EXPECT_TRUE(res.has_value()) << (res.has_value() ? "" : res.error().message);
    return res.has_value() ? res->stdout_text : std::string{};
  };

  const std::string direct_out = run_design(*comp.design);
  EXPECT_NE(direct_out.find("DEF:11:100:42:42:84\n"), std::string::npos) << direct_out;

  const auto cache_path =
      std::filesystem::temp_directory_path() / "svpp_p0_3a_default_arg_ctx.ircache";
  const auto saved = svpp::sim::SaveSimDesignCache(*comp.design, cache_path, "p0_3a_fp");
  ASSERT_TRUE(saved.has_value()) << saved.error().message;
  const auto loaded = svpp::sim::LoadSimDesignCache(cache_path, "p0_3a_fp");
  std::error_code ec;
  std::filesystem::remove(cache_path, ec);
  ASSERT_TRUE(loaded.has_value()) << loaded.error().message;

  const std::string cached_out = run_design(*loaded);
  EXPECT_EQ(cached_out, direct_out);
}

TEST(SvppRefCallerLocalTest, ExternPrototypeOnlyDefaultArguments) {
  constexpr const char* kSrc = R"sv(
class ExternDefC;
  int bias;
  extern function new(int b = 5);
  extern function int compute(int a = 10, int b = 32);
  extern function int add_bias(int x = bias);
  extern task add_out(input int a = 7, output int res);
endclass

function ExternDefC::new(int b);
  bias = b;
endfunction

function int ExternDefC::compute(int a, int b);
  return a + b;
endfunction

function int ExternDefC::add_bias(int x);
  return x + bias;
endfunction

task ExternDefC::add_out(input int a, output int res);
  res = a * 2;
endtask

module top;
  initial begin
    automatic ExternDefC c = new();
    automatic int r1 = c.compute();
    automatic int r2 = c.compute(5);
    automatic int r3 = c.compute(.b(2));
    automatic int r4 = 0;
    automatic int r5 = c.add_bias();
    c.add_out(.res(r4));
    $display("EXT:%0d:%0d:%0d:%0d:%0d:%0d", c.bias, r1, r2, r3, r4, r5);
    $finish;
  end
endmodule
)sv";
  const std::string out = RunSv(kSrc);
  EXPECT_NE(out.find("EXT:5:42:37:12:14:10\n"), std::string::npos) << out;
}

TEST(SvppRefCallerLocalTest, OutputInoutCopyOutCapturesCallEntryTargets) {
  constexpr const char* kSrc = R"sv(
module top;
  typedef struct packed {
    logic [7:0] b3;
    logic [7:0] b2;
    logic [7:0] b1;
    logic [7:0] b0;
  } word_t;

  class Box;
    int val;
    function new(int v);
      val = v;
    endfunction
  endclass

  int    arr[4];
  int    idx;
  word_t w;
  Box    cur_box;
  Box    alt_box;

  task automatic mutate_idx_and_inout(inout int elem);
    idx = 2;
    #1;
    elem = elem + 5;
  endtask

  task automatic write_two(output int out_i, inout int elem, output logic [7:0] sl);
    out_i = 3;
    elem  = elem + 100;
    sl    = 8'hAB;
  endtask

  function automatic int fn_write_targets(output int out_i, inout int elem,
                                          output logic [7:0] lsl, output int box_v,
                                          output int q_out[$]);
    cur_box = alt_box;
    out_i = 2;
    elem = elem + 50;
    lsl = 8'hCD;
    box_v = 77;
    q_out.push_back(9);
    q_out.push_back(8);
    return elem;
  endfunction

  initial begin
    automatic int da[] = new[3];
    automatic logic [31:0] lw = 32'h0;
    automatic int q_res[$];
    automatic int li = 1;
    automatic int ret;
    Box orig_box;

    arr = '{10, 20, 30, 40};
    idx = 1;
    mutate_idx_and_inout(arr[idx]);
    $display("T1:%0d:%0d", arr[1], arr[2]);

    arr = '{10, 20, 30, 40};
    w = 32'h0;
    idx = 0;
    write_two(idx, arr[idx], w[idx*8 +: 8]);
    $display("T2:%0d:%0d:%0d:%08x", idx, arr[0], arr[3], w);

    orig_box = new(1);
    alt_box = new(2);
    cur_box = orig_box;
    da[0] = 10;
    da[1] = 20;
    da[2] = 30;
    ret = fn_write_targets(li, da[li], lw[li*8 +: 8], cur_box.val, q_res);
    $display("FN:%0d:%0d:%0d:%0d:%08x:%0d:%0d:%0d:%0d",
             ret, li, da[1], da[2], lw, orig_box.val, alt_box.val, q_res.size(), q_res[0]);
    $finish;
  end
endmodule
)sv";
  const std::string out = RunSv(kSrc);
  EXPECT_NE(out.find("T1:25:30\n"), std::string::npos) << out;
  EXPECT_NE(out.find("T2:3:110:40:000000ab\n"), std::string::npos) << out;
  EXPECT_NE(out.find("FN:70:2:70:30:0000cd00:77:2:2:9\n"), std::string::npos) << out;
}

TEST(SvppRefCallerLocalTest, VirtualMethodRefDispatchAllReceiverKinds) {
  constexpr const char* kSrc = R"sv(
class VBase;
  virtual function void bump(ref int v, ref int a[2], const ref int c);
    v    = v + 1;
    a[0] = a[0] + c;
  endfunction
  virtual function int bump_with_out(output int out_v, ref int v);
    out_v = v + 100;
    v = v + 2;
    return out_v;
  endfunction
endclass

class VDerived extends VBase;
  virtual function void bump(ref int v, ref int a[2], const ref int c);
    v    = v + 10;
    a[1] = a[1] + c * 2;
  endfunction
  virtual function int bump_with_out(output int out_v, ref int v);
    out_v = v + 200;
    v = v + 5;
    return out_v;
  endfunction
endclass

module top;
  int mod_arr[2];
  VBase cls_arr[2];

  function automatic VBase get_base(VBase b);
    return b;
  endfunction

  function automatic void fwd_const_ref(VBase b, ref int v, ref int a[2], const ref int cr);
    get_base(b).bump(v, a, cr);
  endfunction

  initial begin
    automatic VBase    b0 = new();
    automatic VDerived d  = new();
    automatic VBase    b  = d;
    automatic int      v  = 0;
    automatic int      a[2] = '{1, 2};
    automatic int      k  = 3;
    automatic int      out_v = -1;
    automatic int      ret;

    mod_arr = '{10, 20};
    cls_arr[0] = d;
    cls_arr[1] = b0;

    b.bump(v, a, k);
    fwd_const_ref(b, v, a, k);
    (1'b1 ? d : b0).bump(v, a, k);
    VBase'(d).bump(v, a, k);
    cls_arr[0].bump(v, mod_arr, k);
    ret = get_base(b).bump_with_out(out_v, v);

    $display("VR:%0d:%0d:%0d:%0d:%0d:%0d:%0d", v, a[0], a[1], mod_arr[0], mod_arr[1], out_v, ret);
    $finish;
  end
endmodule
)sv";
  const std::string out = RunSv(kSrc);
  // v: 5 * 10 + 5 = 55; a[0]=1, a[1]=2 + 4*6 = 26; mod_arr[0]=10, mod_arr[1]=26; out_v=250, ret=250
  EXPECT_NE(out.find("VR:55:1:26:10:26:250:250\n"), std::string::npos) << out;
}

TEST(SvppRefCallerLocalTest, CapturedOutTargetSurvivesGcAcrossDelay) {
  constexpr const char* kSrc = R"sv(
class Holder;
  int val;
  function new(int v);
    val = v;
  endfunction
endclass

module top;
  Holder g_box;
  int g_da[];
  Holder survivors[$];
  int surv_da[];

  task automatic delayed_write(inout int box_v, inout int elem_v);
    automatic Holder tmp;
    automatic int tmp_da[];
    automatic int i;
    // Drop the caller's references so ONLY `captured_out_targets` keeps g_box / g_da live.
    g_box = null;
    g_da = new[0];
    // Allocate heavily across delays to trigger multiple GC sweeps and test slot reuse safety.
    for (i = 0; i < 64; i++) begin
      tmp = new(1000 + i);
      tmp_da = new[2];
      tmp_da[0] = 2000 + i;
      #1;
    end
    // Retain fresh handles: without GC tracing of captured targets, their slots get recycled
    // and overwritten by the copy-out of `box_v` and `elem_v` on return.
    tmp = new(555);
    survivors.push_back(tmp);
    surv_da = new[2];
    surv_da[0] = 888;
    box_v = box_v + 7;
    elem_v = elem_v + 9;
  endtask

  initial begin
    g_box = new(30);
    g_da = new[2];
    g_da[0] = 40;
    g_da[1] = 50;
    delayed_write(g_box.val, g_da[0]);
    $display("GC_OK:surv=%0d:da=%0d", survivors[0].val, surv_da[0]);
    $finish;
  end
endmodule
)sv";
  const auto comp =
      svpp::frontend::CompileStringWithDiagnostics("captured_out_gc.sv", std::string(kSrc));
  ASSERT_TRUE(comp.Ok() && comp.design.has_value()) << FormatDiagnostics(comp);
  svpp::sim::RunOptions opts;
  opts.max_time = 10000;
  opts.hvl_gc_threshold = 4;
  svpp::sim::Kernel kernel(*comp.design, opts);
  const auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().message;
  EXPECT_NE(res->stdout_text.find("GC_OK:surv=555:da=888\n"), std::string::npos)
      << res->stdout_text;
}

}  // namespace
