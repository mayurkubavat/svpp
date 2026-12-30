// =============================================================================
// tests/sim/svpp_mixed_method_args_test.cpp
// =============================================================================
// IEEE 1800-2023 §13.5.4 / §8.20: Mixed positional + named arguments on class,
// virtual, bare-`this`, and virtual-interface method calls, including skipped
// defaulted parameters, `output`/`inout`/`ref` binding by name, and illegal
// call-site diagnostics.
// =============================================================================

#include <gtest/gtest.h>

#include <string>

#include "svpp/frontend/lower.hpp"
#include "svpp/sim/kernel.hpp"

namespace {

svpp::Result<svpp::sim::RunResult> CompileAndRun(const std::string& src,
                                                 const svpp::frontend::CompileOptions& copts = {},
                                                 svpp::sim::RunOptions ropts = {}) {
  auto design = svpp::frontend::CompileString("mixed_method_args_test.sv", src, copts);
  if (!design.has_value()) {
    return std::unexpected(design.error());
  }
  svpp::sim::Kernel kernel(*design, std::move(ropts));
  return kernel.Run();
}

svpp::frontend::CompileResult CheckOnly(const std::string& src,
                                        svpp::frontend::CompileOptions copts = {}) {
  return svpp::frontend::CompileStringWithDiagnostics("mixed_method_args_check.sv", src, copts);
}

// =============================================================================
// 1. Class function & task calls with mixed positional + named args
// =============================================================================

TEST(SvppMixedMethodArgsTest, ClassFunctionAndTaskMixedPositionalAndNamedSkippingDefaults) {
  constexpr const char* kSrc = R"sv(
    class Calc;
      int last_a;
      int last_b;
      int last_c;
      int last_opt;
      string last_tag;

      function int combine(int a = 1, int b = 20, int c = 300, int opt = 4000);
        return a + b + c + opt;
      endfunction

      function string describe(int id, string mid = "MID", string tag = "END");
        return $sformatf("%0d:%s:%s", id, mid, tag);
      endfunction

      task record(int a = 1, int b = 2, int c = 3, int opt = 4, string tag = "DEF");
        #1;
        last_a = a;
        last_b = b;
        last_c = c;
        last_opt = opt;
        last_tag = tag;
      endtask

      function int call_self_func();
        return combine(10, .opt(99));
      endfunction

      task call_self_task();
        record(7, .c(70), .tag("SELF"));
      endtask
    endclass

    module top;
      initial begin
        automatic Calc obj = new();
        $display("f1=%0d", obj.combine(10, .c(30)));
        $display("f2=%0d", obj.combine(1, 2, .opt(99)));
        $display("f3=%0d", obj.call_self_func());
        $display("s1=%s", obj.describe(5, .tag("TAIL")));

        obj.record(10, .c(30));
        $display("t1=%0d,%0d,%0d,%0d,%s", obj.last_a, obj.last_b, obj.last_c, obj.last_opt,
                 obj.last_tag);

        obj.record(1, 2, .opt(99));
        $display("t2=%0d,%0d,%0d,%0d,%s", obj.last_a, obj.last_b, obj.last_c, obj.last_opt,
                 obj.last_tag);

        obj.call_self_task();
        $display("t3=%0d,%0d,%0d,%0d,%s", obj.last_a, obj.last_b, obj.last_c, obj.last_opt,
                 obj.last_tag);
      end
    endmodule
  )sv";

  const auto res = CompileAndRun(kSrc);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text,
            "f1=4060\n"
            "f2=402\n"
            "f3=429\n"
            "s1=5:MID:TAIL\n"
            "t1=10,2,30,4,DEF\n"
            "t2=1,2,3,99,DEF\n"
            "t3=7,2,70,4,SELF\n");
}

// =============================================================================
// 2. Virtual method dispatch through base handle (IEEE 1800-2023 §8.20)
// =============================================================================

TEST(SvppMixedMethodArgsTest, VirtualMethodCallsThroughBaseHandleBindStaticDefaults) {
  constexpr const char* kSrc = R"sv(
    class Base;
      int logged;

      virtual function int compute(int a = 10, int b = 20, int c = 30);
        return a * 100 + b * 10 + c;
      endfunction

      virtual task capture(int a = 5, int b = 6, int c = 7);
        #1;
        logged = a + b + c;
      endtask
    endclass

    class Derived extends Base;
      virtual function int compute(int a = 100, int b = 200, int c = 300);
        return (a * 100 + b * 10 + c) + 1;
      endfunction

      virtual task capture(int a = 50, int b = 60, int c = 70);
        #1;
        logged = a * 100 + b * 10 + c;
      endtask
    endclass

    module top;
      initial begin
        automatic Derived d = new();
        automatic Base b = d;
        // Static type of `b` is Base (defaults a=10, b=20, c=30), dynamic target is Derived.
        $display("base_mix=%0d", b.compute(1, .c(3)));
        $display("base_def=%0d", b.compute());
        // Static type of `d` is Derived (defaults a=100, b=200, c=300).
        $display("der_mix=%0d", d.compute(1, .c(3)));

        b.capture(2, .c(9));
        $display("base_task=%0d", b.logged);

        d.capture(2, .c(9));
        $display("der_task=%0d", d.logged);
      end
    endmodule
  )sv";

  const auto res = CompileAndRun(kSrc);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text,
            "base_mix=304\n"
            "base_def=1231\n"
            "der_mix=2104\n"
            "base_task=269\n"
            "der_task=809\n");
}

// =============================================================================
// 3. Pure named arguments in reversed order
// =============================================================================

TEST(SvppMixedMethodArgsTest, PureNamedArgumentsInReversedOrder) {
  constexpr const char* kSrc = R"sv(
    class Packer;
      int out_val;

      function int pack3(int a = 1, int b = 2, int c = 3);
        return a * 100 + b * 10 + c;
      endfunction

      function void store3(int a = 1, int b = 2, int c = 3);
        out_val = a * 100 + b * 10 + c;
      endfunction
    endclass

    module top;
      initial begin
        automatic Packer p = new();
        $display("rev_all=%0d", p.pack3(.c(9), .b(8), .a(7)));
        $display("rev_skip=%0d", p.pack3(.c(3), .a(1)));
        p.store3(.c(6), .a(4));
        $display("void_rev=%0d", p.out_val);
      end
    endmodule
  )sv";

  const auto res = CompileAndRun(kSrc);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text,
            "rev_all=789\n"
            "rev_skip=123\n"
            "void_rev=426\n");
}

// =============================================================================
// 4. `output`, `inout`, `ref`, and `const ref` bound by name
// =============================================================================

TEST(SvppMixedMethodArgsTest, OutputInoutAndRefBoundByNameOnClassAndVirtualMethods) {
  constexpr const char* kSrc = R"sv(
    class Mutator;
      virtual function int transform(input int scale = 2, output int prod, inout int acc,
                                     ref int live, const ref int bias);
        prod = scale * bias;
        acc = acc + prod;
        live = live + scale;
        return prod + acc + live;
      endfunction

      virtual task step(input int a = 3, input int b = 4, output int sum_out, inout int io_v,
                        ref int ref_v);
        #1;
        sum_out = a + b;
        io_v = io_v * a;
        ref_v = ref_v + b;
      endtask
    endclass

    class MutatorSub extends Mutator;
      virtual function int transform(input int scale = 10, output int prod, inout int acc,
                                     ref int live, const ref int bias);
        prod = scale * bias + 1;
        acc = acc + prod;
        live = live + scale + 1;
        return prod + acc + live;
      endfunction
    endclass

    module top;
      initial begin
        automatic Mutator m = new();
        automatic MutatorSub sub = new();
        automatic Mutator base_h = sub;
        automatic int p = 0;
        automatic int a = 10;
        automatic int lv = 5;
        automatic int b = 7;
        automatic int rv = 0;
        automatic int s_out = 0;
        automatic int io_val = 4;
        automatic int r_val = 20;

        // Reordered named args skipping defaulted `scale` (= 2).
        rv = m.transform(.bias(b), .live(lv), .acc(a), .prod(p));
        $display("fn=%0d,%0d,%0d,%0d", rv, p, a, lv);

        // Virtual dispatch through base handle skipping defaulted `scale` (Base default = 2).
        p = 0;
        a = 10;
        lv = 5;
        rv = base_h.transform(.live(lv), .bias(b), .prod(p), .acc(a));
        $display("vfn=%0d,%0d,%0d,%0d", rv, p, a, lv);

        // Mixed positional + named task call skipping middle default `b` (= 4).
        m.step(5, .ref_v(r_val), .io_v(io_val), .sum_out(s_out));
        $display("tsk=%0d,%0d,%0d", s_out, io_val, r_val);
      end
    endmodule
  )sv";

  const auto res = CompileAndRun(kSrc);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text,
            "fn=45,14,24,7\n"
            "vfn=48,15,25,8\n"
            "tsk=9,20,24\n");
}

// =============================================================================
// 5. Virtual interface (`vif.m(...)`) mixed positional + named calls
// =============================================================================

TEST(SvppMixedMethodArgsTest, VirtualInterfaceMethodsSupportMixedAndNamedArgs) {
  constexpr const char* kSrc = R"sv(
    interface bus_if;
      int latched;

      function automatic int calc(int a = 1, int b = 20, int c = 300);
        return a + b + c;
      endfunction

      task automatic drive(int addr = 4, int burst = 8, int data = 16, output int total);
        #1;
        latched = addr + burst + data;
        total = latched;
      endtask
    endinterface

    class Driver;
      virtual bus_if vif;

      function new(virtual bus_if v);
        vif = v;
      endfunction

      task run();
        automatic int f_res;
        automatic int t_out;
        f_res = vif.calc(2, .c(500));
        vif.drive(10, .total(t_out), .data(40));
        $display("vif=%0d,%0d,%0d", f_res, t_out, vif.latched);
      endtask
    endclass

    module top;
      bus_if u_if();
      initial begin
        automatic Driver drv = new(u_if);
        drv.run();
      end
    endmodule
  )sv";

  const auto res = CompileAndRun(kSrc);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text, "vif=522,58,58\n");
}

// =============================================================================
// 6. IEEE 1800-2023 §13.5.4 error diagnostics
// =============================================================================

TEST(SvppMixedMethodArgsTest, RejectPositionalAfterNamedAndDuplicateBindings) {
  // Positional argument after named argument (expression call).
  {
    constexpr const char* kSrc = R"sv(
      class C;
        function int f(int a = 1, int b = 2);
          return a + b;
        endfunction
      endclass
      module top;
        initial begin
          automatic C c = new();
          automatic int x = c.f(.a(10), 20);
          $display("%0d", x);
        end
      endmodule
    )sv";
    const auto res = CheckOnly(kSrc);
    ASSERT_FALSE(res.Ok());
    EXPECT_NE(res.diagnostics.FirstError().message.find("positional argument after named"),
              std::string::npos)
        << res.diagnostics.FirstError().Format();
  }

  // Positional argument after named argument (statement call).
  {
    constexpr const char* kSrc = R"sv(
      class C;
        task t(int a = 1, int b = 2);
          #1;
        endtask
      endclass
      module top;
        initial begin
          automatic C c = new();
          c.t(.b(10), 20);
        end
      endmodule
    )sv";
    const auto res = CheckOnly(kSrc);
    ASSERT_FALSE(res.Ok());
    EXPECT_NE(res.diagnostics.FirstError().message.find("positional argument after named"),
              std::string::npos)
        << res.diagnostics.FirstError().Format();
  }

  // Duplicate named + named binding.
  {
    constexpr const char* kSrc = R"sv(
      class C;
        function int f(int a = 1, int b = 2);
          return a + b;
        endfunction
      endclass
      module top;
        initial begin
          automatic C c = new();
          automatic int x = c.f(.a(10), .a(20));
          $display("%0d", x);
        end
      endmodule
    )sv";
    const auto res = CheckOnly(kSrc);
    ASSERT_FALSE(res.Ok());
    EXPECT_NE(res.diagnostics.FirstError().message.find("duplicate argument binding"),
              std::string::npos)
        << res.diagnostics.FirstError().Format();
  }

  // Duplicate positional + named binding of the same formal parameter.
  {
    constexpr const char* kSrc = R"sv(
      class C;
        function int f(int a = 1, int b = 2);
          return a + b;
        endfunction
      endclass
      module top;
        initial begin
          automatic C c = new();
          automatic int x = c.f(10, .a(20));
          $display("%0d", x);
        end
      endmodule
    )sv";
    const auto res = CheckOnly(kSrc);
    ASSERT_FALSE(res.Ok());
    EXPECT_NE(res.diagnostics.FirstError().message.find("duplicate argument binding"),
              std::string::npos)
        << res.diagnostics.FirstError().Format();
  }

  // Unknown named argument on class method.
  {
    constexpr const char* kSrc = R"sv(
      class C;
        function int f(int a = 1, int b = 2);
          return a + b;
        endfunction
      endclass
      module top;
        initial begin
          automatic C c = new();
          automatic int x = c.f(1, .nonexistent(2));
          $display("%0d", x);
        end
      endmodule
    )sv";
    const auto res = CheckOnly(kSrc);
    ASSERT_FALSE(res.Ok());
    EXPECT_NE(res.diagnostics.FirstError().message.find("unknown named argument"),
              std::string::npos)
        << res.diagnostics.FirstError().Format();
  }

  // Forwarding `const ref` into a mutable `ref` parameter bound by name is still rejected.
  {
    constexpr const char* kSrc = R"sv(
      class C;
        function void mut(int a = 1, ref int target);
          target = a;
        endfunction
        function void bad(const ref int x);
          mut(.target(x));
        endfunction
      endclass
      module top;
        initial begin
          automatic C c = new();
          automatic int v = 1;
          c.bad(v);
        end
      endmodule
    )sv";
    const auto res = CheckOnly(kSrc);
    ASSERT_FALSE(res.Ok());
  }
}

}  // namespace
