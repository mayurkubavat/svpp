// =============================================================================
// tests/sim/svpp_ieee_clauses_test.cpp — IEEE 1800-2023 Clause Conformance Suite
// =============================================================================
// Self-contained GoogleTest suite locking in every IEEE 1800-2023 conformance
// fix discovered via the sv-tests chapter-by-chapter scoreboard (Track 3),
// ensuring permanent coverage in CTest, Sim-Only, and ASan/UBSan builds without
// requiring any external corpus.
// =============================================================================

#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>
#include <string>

#include "svpp/frontend/lower.hpp"
#include "svpp/sim/kernel.hpp"

namespace {

svpp::Result<svpp::sim::RunResult> CompileAndRun(const std::string& src,
                                                 const svpp::frontend::CompileOptions& copts = {},
                                                 svpp::sim::RunOptions ropts = {}) {
  auto design = svpp::frontend::CompileString("ieee_clauses_test.sv", src, copts);
  if (!design.has_value()) {
    return std::unexpected(design.error());
  }
  svpp::sim::Kernel kernel(*design, std::move(ropts));
  return kernel.Run();
}

svpp::frontend::CompileResult CheckOnly(const std::string& src,
                                        svpp::frontend::CompileOptions copts = {}) {
  copts.allow_no_modules = true;
  return svpp::frontend::CompileStringWithDiagnostics("ieee_clauses_check.sv", src, copts);
}

// =============================================================================
// 1. P0 Crash Regression: Empty Macro Arguments & $display Null Args (§21.2.1 / §22.5.1)
// =============================================================================

TEST(SvppIeeeClausesTest, EmptyMacroArgsDisplayDoesNotCrashAndPrintsSpace) {
  constexpr const char* kSrc = R"sv(
    `define D(x,y) initial $display("start", x , y, "end");
    `define MACRO1(a=5,b="B",c) initial $display(a,,b,,c);
    module top();
      `D("msg1", )
      `D(, "msg2")
      `D(,)
      `MACRO1(1, , 3)
      `MACRO1(, 2, )
    endmodule
  )sv";
  const auto res = CompileAndRun(kSrc);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_NE(res->stdout_text.find("startmsg1"), std::string::npos);
  EXPECT_NE(res->stdout_text.find("end"), std::string::npos);
  EXPECT_NE(res->stdout_text.find("1 B 3"), std::string::npos);
}

// =============================================================================
// 2. IEEE §5.6.4 / §22.14 `begin_keywords` & `end_keywords`
// =============================================================================

TEST(SvppIeeeClausesTest, BeginKeywordsAllowsLegacyVerilogIdentifiers) {
  constexpr const char* kSrc = R"sv(
    `begin_keywords "1364-2001"
    module top();
      reg logic;
      initial begin
        logic = 1'b1;
        $display("logic=%0d", logic);
      end
    endmodule
    `end_keywords
  )sv";
  const auto res = CompileAndRun(kSrc);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_NE(res->stdout_text.find("logic=1"), std::string::npos);
}

TEST(SvppIeeeClausesTest, EndKeywordsWithoutBeginRejected) {
  const auto res = CheckOnly("`end_keywords\n");
  EXPECT_FALSE(res.Ok());
}

// =============================================================================
// 3. IEEE §5.7.1 Octal Literals (Sized, Unsized, 4-State X/Z)
// =============================================================================

TEST(SvppIeeeClausesTest, OctalIntegerLiteralsEvaluateAccurately) {
  constexpr const char* kSrc = R"sv(
    module top();
      logic [31:0] a;
      logic [5:0] b;
      initial begin
        a = 'o7460;
        b = 6'o7x;
        $display("a=%0d b=%b", a, b);
      end
    endmodule
  )sv";
  const auto res = CompileAndRun(kSrc);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  // 07460 octal == 3888 decimal; 6'o7x == 6'b111xxx
  EXPECT_NE(res->stdout_text.find("a=3888 b=111xxx"), std::string::npos);
}

// =============================================================================
// 4. IEEE §5.10 / §5.11 Assignment Patterns & §5.12 Attributes `(* ... *)`
// =============================================================================

TEST(SvppIeeeClausesTest, AttributesEverywhereAndPreserveAtStarSensitivity) {
  constexpr const char* kSrc = R"sv(
    (* optimize_power = 1 *)
    module top();
      (* fsm_state *) logic [7:0] a;
      (* fsm_state = 0 *) logic [7:0] b;
      logic [7:0] y;

      always @(*) begin
        (* full_case, parallel_case *)
        case (a[1:0])
          2'b00: y = a + (* mode = "cla" *) b;
          default: y = a[0] ? (* no_glitch *) b : a;
        endcase
      end

      initial begin
        a = 8'd4;
        b = 8'd7;
        #1;
        $display("y=%0d", y);
      end
    endmodule
  )sv";
  const auto res = CompileAndRun(kSrc);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_NE(res->stdout_text.find("y=11"), std::string::npos);
}

TEST(SvppIeeeClausesTest, AssignmentPatternsTypeKeyIndexKeyAndReplication) {
  constexpr const char* kSrc = R"sv(
    module top();
      typedef struct { int a; int b; } ms_t;
      ms_t ms;
      typedef int triple [1:3];
      triple b = '{1:1, default:0};
      int n[1:2][1:6] = '{2{'{3{4, 5}}}};
      initial begin
        ms = '{default:1, int:0};
      end
    endmodule
  )sv";
  const auto res = CheckOnly(kSrc);
  EXPECT_TRUE(res.Ok()) << res.diagnostics.FirstError().Format();
}

// =============================================================================
// 5. IEEE §6 Data Types: nettype, scalared/vectored, enum ranges, type()
// =============================================================================

TEST(SvppIeeeClausesTest, Chapter6NettypeScalaredEnumRangeAndTypeOp) {
  constexpr const char* kSrc = R"sv(
    module top #(parameter type T = type(logic [11:0])) ();
      nettype real real_net;
      tri1 scalared [15:0] sv_vec = 0;
      wire vectored [7:0] vv_vec;
      enum {start = 10, step[4], stop[11:13]} e;
      real a = 1.5;
      real b = 2.5;
      var type(a + b) c;
      initial begin
        e = stop13;
        case (type(T))
          type(logic[11:0]): $display("e=%0d step3=%0d", e, step3);
          default: $stop;
        endcase
      end
    endmodule
  )sv";
  const auto res = CompileAndRun(kSrc);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  // start=10, step0=11, step1=12, step2=13, step3=14, stop11=15, stop12=16, stop13=17
  EXPECT_NE(res->stdout_text.find("e=17 step3=14"), std::string::npos);
}

// =============================================================================
// 6. IEEE §8.12 Shallow Copy & §8.26 Interface Classes / implements
// =============================================================================

TEST(SvppIeeeClausesTest, InterfaceClassImplementsAndShallowCopy) {
  constexpr const char* kSrc = R"sv(
    module top();
      interface class ihello#(type T = int);
        pure virtual function void hello(T v);
      endclass

      interface class iextra;
        pure virtual function void ping();
      endclass

      interface class icombined extends ihello#(int), iextra;
      endclass

      class Hello implements ihello#(int), iextra;
        int x;
        virtual function void hello(int v);
          x = v;
        endfunction
        virtual function void ping();
          $display("x=%0d", x);
        endfunction
      endclass

      Hello obj0;
      Hello obj1;
      initial begin
        obj0 = new;
        obj0.hello(42);
        obj0.ping();
        obj1 = new obj0;
      end
    endmodule
  )sv";
  const auto res = CompileAndRun(kSrc);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_NE(res->stdout_text.find("x=42"), std::string::npos);
}

// =============================================================================
// 7. IEEE §9 Labels/Event iff/Repeat, §10.3.3 Net Delay, §11.11/§11.12 let
// =============================================================================

TEST(SvppIeeeClausesTest, LabelsEventIffRepeatNetDelayMinTypMaxAndLet) {
  constexpr const char* kSrc = R"sv(
    macromodule top();
      wire #10 w;
      logic clk = 0;
      logic en = 1;
      logic [3:0] a = 12;
      logic [3:0] b = 15;
      logic [3:0] c = 7;
      logic d;
      logic y;

      assign w = a[0];

      let op(x, y_in, z) = |((x | y_in) & z);

      always @(posedge clk iff en == 1)
        y <= a[0];

      initial
        seq_lbl: begin
          #(10:20:30) d = op(.x(a), .y_in(b), .z(c));
          $display("t=%0t d=%0d", $time, d);
        end: seq_lbl

      initial
        par_lbl: fork
          y = repeat(2) @(posedge clk) a[0];
        join_none: par_lbl
    endmodule
  )sv";
  const auto res = CompileAndRun(kSrc);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_NE(res->stdout_text.find("t=20 d=1"), std::string::npos);
}

// =============================================================================
// 8. IEEE §12.6 Multi-Variable Pattern Matching, §14.3 Global Clocking, §16 SVA
// =============================================================================

TEST(SvppIeeeClausesTest, PatternMatchingGlobalClockingAndDeferredAsserts) {
  constexpr const char* kSrc = R"sv(
    module top();
      logic clk = 0;
      logic a = 1;
      logic b = 1;

      global clocking ck1 @(posedge clk); endclocking
      assert final (a != 0);
      assert #0 (a != 0);
      assert property (@(posedge clk) a iff b);

      typedef union tagged {
        struct { bit [3:0] val1, val2; } s_a;
        struct { bit [7:0] val1, val2; } s_b;
      } u_t;
      u_t tmp;

      initial begin
        expect (@(posedge clk) a ##1 b);
        case (tmp) matches
          tagged s_a '{.v1, .v2}: $display("a %0d %0d", v1, v2);
          tagged s_b '{0, .v}: $display("b %0d", v);
        endcase
        if (tmp matches tagged s_a '{4'b01zx, .v})
          $display("if %0d", v);
      end
    endmodule
  )sv";
  const auto res = CheckOnly(kSrc);
  EXPECT_TRUE(res.Ok()) << res.diagnostics.FirstError().Format();
}

// =============================================================================
// 9. IEEE §18.16 randcase, §18.17 randsequence, §18.5.14.2 disable soft, $unit fn
// =============================================================================

TEST(SvppIeeeClausesTest, UnitFunctionRandcaseAndRandsequenceFullSemantics) {
  constexpr const char* kSrc = R"sv(
    function int run_randcase(int y);
      int a;
      randcase
        y - y : a = 5;
        y + y : a = 10;
      endcase
      return a;
    endfunction

    function automatic int run_randseq_all();
      int x = 0;
      int sw = 1;
      randsequence(main)
        main : first second third fourth fifth;
        first : w_hi := 1 | w_lo := 0;
        w_hi : { x = x + 2; };
        w_lo : { x = x + 99; };
        second : if (sw) add(10) else add(1);
        third : case (sw)
          0 : add(100);
          1 : repeat(3) add(2);
          default : add(200);
        endcase;
        fourth : rand join (0.5) add(5) early_ret;
        early_ret : { x = x + 4; return; x = x + 500; };
        fifth : { break; } add(1000);
        void add(int v) : { x = x + v; };
      endsequence
      return x;
    endfunction

    module top();
      initial begin
        // 2 + 10 + 3*2 + 5 + 4 = 27
        $display("rc=%0d rs=%0d", run_randcase(6), run_randseq_all());
      end
    endmodule
  )sv";
  const auto res = CompileAndRun(kSrc);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_NE(res->stdout_text.find("rc=10 rs=27"), std::string::npos);
}

TEST(SvppIeeeClausesTest, RandsequenceUnknownProductionRejected) {
  constexpr const char* kSrc = R"sv(
    function int F();
      int x = 0;
      randsequence(main)
        main : first typo_prod;
        first : { x = 1; };
      endsequence
      return x;
    endfunction
  )sv";
  const auto res = CheckOnly(kSrc);
  EXPECT_FALSE(res.Ok());
}

#ifdef SVPP_HAS_CRAVE
TEST(SvppIeeeClausesTest, DisableSoftConstraintAccepted) {
  svpp::frontend::CompileOptions copts;
  copts.features.enable_crv = true;
  constexpr const char* kSrc = R"sv(
    class C;
      rand int b;
      constraint c1 { soft b > 4; }
      constraint c2 { disable soft b; }
      constraint c3 { soft b == 20; }
    endclass
  )sv";
  const auto res = CheckOnly(kSrc, copts);
  EXPECT_TRUE(res.Ok()) << res.diagnostics.FirstError().Format();
}
#endif

// =============================================================================
// 10. IEEE §20.6 $typename(type) & §22 Preprocessor Directives Validation
// =============================================================================

TEST(SvppIeeeClausesTest, TypenameTypeArgumentAndModuleLessCheck) {
  constexpr const char* kSrc = R"sv(
    module top();
      initial begin
        $display("tn=%s", $typename(logic [3:0]));
      end
    endmodule
  )sv";
  const auto res = CompileAndRun(kSrc);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_NE(res->stdout_text.find("tn="), std::string::npos);

  // Module-less valid preprocessing unit passes allow_no_modules check.
  const auto pp_only = CheckOnly("`define FOUR 4\n`pragma reset protect\n`line 10 \"a.sv\" 1\n");
  EXPECT_TRUE(pp_only.Ok()) << pp_only.diagnostics.FirstError().Format();
}

TEST(SvppIeeeClausesTest, PreprocessorDirectivesStrictNegativeChecks) {
  // Cannot redefine compiler directive as macro (§22.5.1).
  EXPECT_FALSE(CheckOnly("`define define \"illegal\"\n").Ok());
  // Too many actual arguments to function-like macro (§22.5.1).
  EXPECT_FALSE(CheckOnly("`define D(x,y) x+y\n`D(,,)\n").Ok());
  // Missing pragma name (§22.11).
  EXPECT_FALSE(CheckOnly("`pragma\n").Ok());
  // Illegal `line forms (§22.12).
  EXPECT_FALSE(CheckOnly("`line 1 \"somefile\" 3\n").Ok());
  EXPECT_FALSE(CheckOnly("`line 1 somefile 2\n").Ok());
  EXPECT_FALSE(CheckOnly("`line -12 \"somefile\" 1\n").Ok());
  EXPECT_FALSE(CheckOnly("`line 1 \"somefile\"\n").Ok());
  EXPECT_FALSE(CheckOnly("`line 1\n").Ok());
  // Illegal `unconnected_drive / `nounconnected_drive (§22.9).
  EXPECT_FALSE(CheckOnly("`unconnected_drive\n`nounconnected_drive\n").Ok());
  EXPECT_FALSE(CheckOnly("`unconnected_drive pull2\n`nounconnected_drive\n").Ok());
  EXPECT_FALSE(CheckOnly("`unconnected_drive pull0\n`nounconnected_drive pull0\n").Ok());
}

TEST(SvppIeeeClausesTest, IncludeViaMacroExpansionWorks) {
  const auto tmp_dir = std::filesystem::temp_directory_path() / "svpp_ieee_clauses_inc_macro_test";
  std::filesystem::create_directories(tmp_dir);
  const auto inc_file = tmp_dir / "inc_target.sv";
  {
    std::ofstream ofs(inc_file);
    ofs << "`define INC_VAL 77\n";
  }
  svpp::frontend::CompileOptions copts;
  copts.include_dirs.push_back(tmp_dir);
  constexpr const char* kSrc = R"sv(
    `define MAKE_STR(f) `"f`"
    `include `MAKE_STR(inc_target.sv)
    module top();
      initial $display("v=%0d", `INC_VAL);
    endmodule
  )sv";
  const auto res = CompileAndRun(kSrc, copts);
  std::filesystem::remove_all(tmp_dir);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_NE(res->stdout_text.find("v=77"), std::string::npos);
}

TEST(SvppIeeeClausesTest, InterfacePortAfterDirectionalPortAndTypedefInheritance) {
  constexpr const char* kSrc = R"sv(
    typedef logic [7:0] byte_t;

    interface my_if(input logic clk);
      logic a, b;
      modport mp(input a, output b);
    endinterface

    module child_if_after(input logic clk, my_if bus);
      always_ff @(posedge clk) bus.b <= bus.a;
    endmodule

    module child_mp_after(input logic clk, my_if.mp bus);
      always_ff @(posedge clk) bus.b <= bus.a;
    endmodule

    module child_gen_after(input logic clk, interface bus);
      always_ff @(posedge clk) bus.b <= bus.a;
    endmodule

    module child_if_before(my_if bus, input logic clk);
      always_ff @(posedge clk) bus.b <= bus.a;
    endmodule

    module child_typedef_input(input logic clk, byte_t din, output byte_t dout);
      always_ff @(posedge clk) dout <= din;
    endmodule

    module top;
      logic clk = 0;
      always #5 clk = ~clk;

      my_if u_if1(.clk(clk));
      my_if u_if2(.clk(clk));
      my_if u_if3(.clk(clk));
      my_if u_if4(.clk(clk));
      byte_t td_in = 8'h3C;
      byte_t td_out;

      child_if_after u_c1(.clk(clk), .bus(u_if1));
      child_mp_after u_c2(.clk(clk), .bus(u_if2.mp));
      child_gen_after u_c3(.clk(clk), .bus(u_if3));
      child_if_before u_c4(.bus(u_if4), .clk(clk));
      child_typedef_input u_c5(.clk(clk), .din(td_in), .dout(td_out));

      initial begin
        u_if1.a = 1'b1;
        u_if2.a = 1'b1;
        u_if3.a = 1'b1;
        u_if4.a = 1'b1;
        repeat (3) @(posedge clk);
        #1;
        $display("IF=%0b%0b%0b%0b TD=0x%02h", u_if1.b, u_if2.b, u_if3.b, u_if4.b, td_out);
        $finish;
      end
    endmodule
  )sv";

  const auto res = CompileAndRun(kSrc);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_NE(res->stdout_text.find("IF=1111 TD=0x3c"), std::string::npos);

  // Explicit directional interface port (`input my_if bus`) is illegal per IEEE 1800-2023 §25.3.2.
  constexpr const char* kIllegalDirIf = R"sv(
    interface my_if; logic a; endinterface
    module bad_child(input my_if bus); endmodule
    module top;
      my_if u_if();
      bad_child u_c(.bus(u_if));
    endmodule
  )sv";
  EXPECT_FALSE(CheckOnly(kIllegalDirIf).Ok());
}

// IEEE 1800-2023 §§6.12, 9.3, 13.4.1 and 13.4.4.
TEST(SvppIeeeClausesTest, RealSelectorsAndEdgeEventsAreRejected) {
  const auto reject = [](const char* body, const char* diagnostic) {
    const auto src =
        std::string("module top; real r; logic [7:0] v; wire w; ") + body + " endmodule";
    const auto result = CheckOnly(src);
    ASSERT_FALSE(result.Ok()) << src;
    EXPECT_TRUE(result.diagnostics.FirstError().message.contains(diagnostic))
        << result.diagnostics.FirstError().Format();
  };
  reject("assign w = r[1];", "select on a real");
  reject("assign w = v[r];", "real index");
  reject("assign w = v[r + 1];", "real index");
  reject("assign w = v[1.25];", "real index");
  reject("assign w = v[$itor(1)];", "real index");
  reject("assign w = v[w ? r : 0];", "real index");
  reject("assign w = v[r:0];", "real index");
  reject("assign w = r[2:1];", "select on a real");
  reject("real samples[2]; assign w = samples[0][1];", "select on a real");
  reject("real samples[2]; initial samples[0][1] = 0;", "select on a real");
  reject("real samples[2]; assign w = v[samples[0]];", "real index");
  reject("real samples[2]; always @(posedge samples[0]) $display(1);", "edge event");
  reject("logic [3:0] a[2]; assign w = a[0][r];", "real index");
  reject("logic [3:0] a[2]; initial a[0][r] = 0;", "real index");
  reject("initial r[0] = 0;", "select on a real");
  reject("initial v[r] = 0;", "real index");
  reject("initial v[r +: 2] = 0;", "real index");
  reject("initial begin real local_r; v = local_r[0]; end", "select on a real");
  reject("always @(posedge r) $display(1);", "edge event");
  reject("always @(negedge r) $display(1);", "edge event");
  reject("always @(edge r) $display(1);", "edge event");
  reject(
      "typedef real sample_t; function sample_t sample(); return r; endfunction "
      "always @(posedge sample()) $display(1);",
      "edge event");
}

TEST(SvppIeeeClausesTest, RealLevelEventsAndIntegralSelectorsAreLegal) {
  const auto result = CheckOnly(R"sv(
    module top;
      real r;
      real samples[2];
      logic [63:0] bits;
      wire a, b;
      assign a = bits[int'(r)];
      assign b = bits[2];
      always @(r) $display(r);
      always @(posedge (r > 0.0)) $display(1);
      initial begin
        samples[0] = 1.5;
        bits[$rtoi(samples[0])] = 1;
      end
    endmodule
  )sv");
  EXPECT_TRUE(result.Ok()) << result.diagnostics.FirstError().Format();
}

TEST(SvppIeeeClausesTest, InvalidSubprogramReturnsAndBlockingFunctionForksAreRejected) {
  const auto reject = [](const char* body, const char* diagnostic) {
    const auto src = std::string("module top; ") + body + " endmodule";
    const auto result = CheckOnly(src);
    ASSERT_FALSE(result.Ok()) << src;
    EXPECT_TRUE(result.diagnostics.FirstError().message.contains(diagnostic))
        << result.diagnostics.FirstError().Format();
  };
  reject("function void f(); return 1; endfunction", "return a value");
  reject("task t; return 1; endtask", "return a value");
  reject("task t; fork begin if (1) return; end join_none endtask", "return from a fork");
  reject("function int f(); fork ; join return 1; endfunction", "join_none");
  reject("function void f(); fork ; join_any endfunction", "join_none");
}

TEST(SvppIeeeClausesTest, ForkAndReturnScopesFollowProcessBoundaries) {
  const auto result = CheckOnly(R"sv(
    module top;
      task t; fork #1; #2; join_any return; endtask
      function void launch();
        fork
          begin fork #1; #2; join end
        join_none
        return;
      endfunction
      function int value(); fork #1; join_none return 1; endfunction
    endmodule
  )sv");
  EXPECT_TRUE(result.Ok()) << result.diagnostics.FirstError().Format();
}

// IEEE 1800-2023 §§6.5, 10.3 and 23.2.2.
TEST(SvppIeeeClausesTest, RedeclarationsAreRejectedWithinOneScope) {
  for (const auto* src :
       {"module top; reg v; wire v; endmodule", "module top; wire v; logic v; endmodule",
        "module top; int v[2]; int v[2]; endmodule", "module top(output v); reg v; endmodule",
        "module top(output logic v); reg v; endmodule",
        "module top(v); output wire v; reg v; endmodule"}) {
    const auto result = CheckOnly(src);
    ASSERT_FALSE(result.Ok()) << src;
    EXPECT_TRUE(result.diagnostics.FirstError().message.contains("redeclaration"))
        << result.diagnostics.FirstError().Format();
  }
}

TEST(SvppIeeeClausesTest, ProceduralNetWritesRejectSelectedAndCompositeTargets) {
  for (const auto* src :
       {"module top(input a,b); wire w; initial w = #10 a & b; endmodule",
        "module top; tri [3:0] w; initial w[2] = 1; endmodule",
        "module top; wire w; logic v; initial {v,w} = 1; endmodule",
        "module top; wire w; logic v; initial {>>{v,w}} = 1; endmodule",
        "module top; wire w[2]; initial w[0] = 1; endmodule",
        "module top; wire w[2]; initial w = '{0,1}; endmodule",
        "module top; wire w; initial assign w = 1; endmodule",
        "module top; wire w; initial w++; endmodule", "module top; wire w; initial --w; endmodule",
        "module top; wire w; int a; initial a = w++; endmodule",
        "module top; wire w; int a; initial a = --w; endmodule",
        "module top; wire w; initial deassign w; endmodule"}) {
    const auto result = CheckOnly(src);
    ASSERT_FALSE(result.Ok()) << src;
    EXPECT_TRUE(result.diagnostics.FirstError().message.contains("procedural assignment to net"))
        << result.diagnostics.FirstError().Format();
  }
}

TEST(SvppIeeeClausesTest, OmittedPortKindsRespectDirectionAndExplicitDataType) {
  for (const auto* src :
       {"module top(input clk, a, output b,c); always_ff @(posedge clk) c <= a; endmodule",
        "module top(output signed [3:0] b); initial b = 1; endmodule",
        "module top(output unsigned [3:0] b); initial b = 1; endmodule",
        "module top(output [3:0] b); initial b = 1; endmodule",
        "module top(output wire logic b); initial b = 1; endmodule",
        "module top(input logic b); initial b = 1; endmodule"}) {
    const auto result = CheckOnly(src);
    ASSERT_FALSE(result.Ok()) << src;
    EXPECT_TRUE(result.diagnostics.FirstError().message.contains("procedural assignment to net"))
        << result.diagnostics.FirstError().Format();
  }
}

TEST(SvppIeeeClausesTest, StreamingUsesLocalArraysAndValidatesFixedWidths) {
  auto run = CompileAndRun(R"sv(
    module top;
      typedef struct packed { bit [3:0] x; bit [3:0] y; } pair_t;
      byte arr[2] = '{8'hff, 8'hff};
      initial begin
        static pair_t arr[2] = '{'{1,2},'{3,4}};
        logic [15:0] data;
        data = {>>{arr}};
        {>>{arr}} = 16'habcd;
        $display("%h %0d %h %h", data, $bits(arr), arr[0].x, arr[1].y);
      end
    endmodule
  )sv");
  ASSERT_TRUE(run.has_value()) << run.error().Format();
  EXPECT_EQ(run->stdout_text, "1234 16 a d\n");
  for (auto statement : {"a = {<<0{b}}", "a = {<<-2{b}}", "{<<n{b}} = a", "a = {<<n{b}}",
                         "a = {>>{a,b}}", "{>>{a,b}} = a"}) {
    auto result =
        CheckOnly(std::string("module top; int a,b,n; initial ") + statement + "; endmodule");
    ASSERT_FALSE(result.Ok()) << statement;
    EXPECT_TRUE(result.diagnostics.FirstError().message.contains("stream"))
        << result.diagnostics.FirstError().Format();
  }
}

TEST(SvppIeeeClausesTest, RejectNonpositiveIndexedPartSelectWidths) {
  for (const auto* expr : {"b[4+:N] = a", "b = a[4-:N]", "b[4-: -1] = a", "b = a[3+:0]"}) {
    auto result = CheckOnly(std::string("module top; parameter int N=0; bit [7:0] a,b; initial ") +
                            expr + "; endmodule");
    ASSERT_FALSE(result.Ok()) << expr;
    EXPECT_TRUE(result.diagnostics.FirstError().message.contains("part-select width"))
        << result.diagnostics.FirstError().Format();
  }
  auto legal = CheckOnly("module top; bit [7:0] a,b; initial b[4+:1] = a[3-:1]; endmodule");
  EXPECT_TRUE(legal.Ok()) << legal.diagnostics.FirstError().Format();
}

TEST(SvppIeeeClausesTest, LocalQueuePatternShadowsModuleNetArray) {
  const auto run = CompileAndRun(R"sv(
    module top;
      wire [7:0] values[2];
      initial begin
        int values[$];
        values = '{1, 2};
        $display("size=%0d", values.size());
      end
    endmodule
  )sv");
  ASSERT_TRUE(run.has_value()) << run.error().Format();
  EXPECT_EQ(run->stdout_text, "size=2\n");
}

TEST(SvppIeeeClausesTest, VariablePortsNestedScopesAndNetDriversRemainLegal) {
  for (const auto* src :
       {"module top(input clk, a, output logic b,c); always_ff @(posedge clk) c <= a; endmodule",
        "module top(output logic signed [3:0] b); initial b = 1; endmodule",
        "module top(output var logic b); initial b = 1; endmodule",
        "module top(b); output b; reg b; initial b = 1; endmodule",
        "module top(input a,b, output w); assign #10 w = a & b; endmodule",
        "module top; logic [3:0] w; int a; initial begin ++w; a = w--; end endmodule",
        "module top; wire w; initial begin force w = 1; release w; end endmodule",
        "module top; wire w; initial begin : inner logic w; w = 1; end endmodule",
        "module top; for (genvar i=0; i<2; i++) begin : g wire w; end endmodule"}) {
    const auto result = CheckOnly(src);
    EXPECT_TRUE(result.Ok()) << result.diagnostics.FirstError().Format();
  }
}

TEST(SvppIeeeClausesTest, AlwaysStarKilledTempAndLoopIndexNoWatchdogTimeout) {
  constexpr const char* kSrc = R"sv(
    module top;
      logic [7:0] a, b, tmp, m, out1, out2, out3;
      logic sel;
      logic [3:0] vec;
      logic [2:0] sum;
      integer i;

      always @(*) begin
        tmp = a + b;
        out1 = tmp + 8'd1;
      end

      always @(*) begin : blk
        logic [7:0] loc;
        loc = a ^ b;
        out2 = loc + 8'd2;
      end

      always @(*) begin
        if (sel)
          m = a;
        else
          m = b;
        out3 = m + 8'd3;
      end

      always @(*) begin
        sum = 3'd0;
        for (i = 0; i < 4; i = i + 1) begin
          sum = sum + {2'b00, vec[i]};
        end
      end

      initial begin
        a = 8'd10;
        b = 8'd5;
        sel = 1'b1;
        vec = 4'b1011;
        #1;
        $display("t1:%0d,%0d,%0d,%0d", out1, out2, out3, sum);
        sel = 1'b0;
        a = 8'd20;
        vec = 4'b1111;
        #1;
        $display("t2:%0d,%0d,%0d,%0d", out1, out2, out3, sum);
      end
    endmodule
  )sv";
  const auto res = CompileAndRun(kSrc);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text, "t1:16,17,13,3\nt2:26,19,8,4\n");
}

TEST(SvppIeeeClausesTest, AlwaysStarIndexedLhsTriggersOnIndexChangeNoSelfLoop) {
  constexpr const char* kSrc = R"sv(
    module top;
      logic [7:0] arr [0:3];
      logic [1:0] idx;
      logic [7:0] d;
      logic [7:0] vec;
      logic [2:0] bit_idx;
      logic [15:0] part;
      logic [1:0] nib_idx;
      logic [3:0] nibble;

      always @(*) begin
        arr[idx] = d;
      end

      always @(*) begin
        vec = 8'h00;
        vec[bit_idx] = 1'b1;
      end

      always @(*) begin
        part = 16'h0000;
        part[nib_idx*4 +: 4] = nibble;
      end

      initial begin
        arr[0] = 8'h00;
        arr[1] = 8'h00;
        arr[2] = 8'h00;
        arr[3] = 8'h00;
        idx = 2'd0;
        d = 8'hA5;
        bit_idx = 3'd2;
        nib_idx = 2'd1;
        nibble = 4'hC;
        #1;
        $display("t1:%h,%h,%h,%h", arr[0], arr[1], vec, part);
        idx = 2'd1;
        bit_idx = 3'd5;
        nib_idx = 2'd3;
        #1;
        $display("t2:%h,%h,%h,%h", arr[0], arr[1], vec, part);
      end
    endmodule
  )sv";
  const auto res = CompileAndRun(kSrc);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text, "t1:a5,00,04,00c0\nt2:a5,a5,20,c000\n");
}

TEST(SvppIeeeClausesTest, AlwaysStarDisableBlockPreservesLiveSensitivity) {
  constexpr const char* kSrc = R"sv(
    module top;
      logic [7:0] a, ext_x, out;
      logic skip;

      always @(*) begin
        begin : blk
          if (skip) disable blk;
          ext_x = a;
        end
        out = ext_x;
      end

      initial begin
        skip = 1'b1;
        a = 8'd10;
        ext_x = 8'd42;
        #1;
        $display("t1:%0d", out);
        ext_x = 8'd99;
        #1;
        $display("t2:%0d", out);
        skip = 1'b0;
        #1;
        $display("t3:%0d", out);
      end
    endmodule
  )sv";
  const auto res = CompileAndRun(kSrc);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text, "t1:42\nt2:99\nt3:10\n");
}

TEST(SvppIeeeClausesTest, AlwaysStarDoWhileKilledCondAndLoopBackEdgeAfterSuspend) {
  constexpr const char* kDoWhileSrc = R"sv(
    module top;
      logic [3:0] d;
      logic [2:0] sum;
      logic keep;
      integer i;

      always @(*) begin
        i = 0;
        sum = 3'd0;
        do begin
          sum = sum + {2'b00, d[i]};
          i = i + 1;
          keep = (i < 4);
        end while (keep);
      end

      initial begin
        d = 4'b1010;
        #1;
        $display("t1:%0d", sum);
        d = 4'b1110;
        #1;
        $display("t2:%0d", sum);
      end
    endmodule
  )sv";
  const auto res = CompileAndRun(kDoWhileSrc);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text, "t1:2\nt2:3\n");

  constexpr const char* kBackEdgeSrc = R"sv(
    module top;
      logic [7:0] a, y;
      integer i;
      initial begin
        a = 8'd1;
        for (i = 0; i < 2; i = i + 1) begin
          y = a;
          #1;
        end
      end
    endmodule
  )sv";
  auto design = svpp::frontend::CompileString("loop_backedge_test.sv", kBackEdgeSrc);
  ASSERT_TRUE(design.has_value()) << design.error().Format();
  const auto sig_a = design->FindSignal("top.a");
  ASSERT_TRUE(sig_a.has_value());
  bool found_read = false;
  for (const svpp::ir::SimProcess& proc : design->processes) {
    if (proc.kind == svpp::ir::SimProcessKind::kInitial) {
      for (svpp::SignalId r : proc.read_signals) {
        if (r == *sig_a) {
          found_read = true;
        }
      }
    }
  }
  EXPECT_TRUE(found_read);
}

TEST(SvppIeeeClausesTest, AlwaysStarTaskOutputArgsAndSuspendingTaskClearsKills) {
  constexpr const char* kTaskOutSrc = R"sv(
    module top;
      logic [7:0] a, out_s;
      logic [7:0] arr [0:3];
      logic [1:0] idx;

      task automatic compute(input logic [7:0] x, output logic [7:0] res);
        res = x + 8'd5;
      endtask

      always @(*) begin
        compute(a, out_s);
      end

      always @(*) begin
        compute(a, arr[idx]);
      end

      initial begin
        arr[0] = 8'd0;
        arr[1] = 8'd0;
        arr[2] = 8'd0;
        arr[3] = 8'd0;
        a = 8'd10;
        idx = 2'd0;
        #1;
        $display("t1:%0d,%0d,%0d", out_s, arr[0], arr[1]);
        idx = 2'd1;
        #1;
        $display("t2:%0d,%0d,%0d", out_s, arr[0], arr[1]);
      end
    endmodule
  )sv";
  auto out_design = svpp::frontend::CompileString("task_output_args_test.sv", kTaskOutSrc);
  ASSERT_TRUE(out_design.has_value()) << out_design.error().Format();
  const auto sig_out = out_design->FindSignal("top.out_s");
  const auto sig_idx = out_design->FindSignal("top.idx");
  ASSERT_TRUE(sig_out.has_value());
  ASSERT_TRUE(sig_idx.has_value());
  bool saw_out_sens = false;
  bool saw_idx_sens = false;
  for (const svpp::ir::SimProcess& proc : out_design->processes) {
    if (proc.kind == svpp::ir::SimProcessKind::kAlways && proc.body != nullptr) {
      if (const auto* ew = std::get_if<svpp::ir::EventWaitIrStmt>(&proc.body->node);
          ew != nullptr) {
        for (const svpp::ir::Sensitivity& ev : ew->events) {
          if (ev.signal == *sig_out) {
            saw_out_sens = true;
          }
          if (ev.signal == *sig_idx) {
            saw_idx_sens = true;
          }
        }
      }
    }
  }
  EXPECT_FALSE(saw_out_sens);
  EXPECT_TRUE(saw_idx_sens);
  const auto out_res = CompileAndRun(kTaskOutSrc);
  ASSERT_TRUE(out_res.has_value()) << out_res.error().Format();
  EXPECT_EQ(out_res->stdout_text, "t1:15,15,0\nt2:15,15,15\n");

  constexpr const char* kSuspTaskSrc = R"sv(
    module top;
      logic [7:0] x, y;
      task automatic wait_one();
        #1;
      endtask
      initial begin
        x = 8'd5;
        wait_one();
        y = x;
      end
    endmodule
  )sv";
  auto susp_design = svpp::frontend::CompileString("susp_task_test.sv", kSuspTaskSrc);
  ASSERT_TRUE(susp_design.has_value()) << susp_design.error().Format();
  const auto sig_x = susp_design->FindSignal("top.x");
  ASSERT_TRUE(sig_x.has_value());
  bool found_x_read = false;
  for (const svpp::ir::SimProcess& proc : susp_design->processes) {
    if (proc.kind == svpp::ir::SimProcessKind::kInitial) {
      for (svpp::SignalId r : proc.read_signals) {
        if (r == *sig_x) {
          found_x_read = true;
        }
      }
    }
  }
  EXPECT_TRUE(found_x_read);
}

TEST(SvppIeeeClausesTest, AlwaysStarArrayMethodWithClauseSignalRead) {
  constexpr const char* kSrc = R"sv(
    module top;
      int a, b, c;
      int arr [0:2];
      int key;

      always @(*) begin
        arr[0] = a;
        arr[1] = b;
        arr[2] = c;
        arr.sort() with (item ^ key);
      end

      initial begin
        a = 0;
        b = 1;
        c = 2;
        key = 0;
        #1;
        $display("t1:%0d,%0d,%0d", arr[0], arr[1], arr[2]);
        key = 3;
        #1;
        $display("t2:%0d,%0d,%0d", arr[0], arr[1], arr[2]);
      end
    endmodule
  )sv";
  const auto res = CompileAndRun(kSrc);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text, "t1:0,1,2\nt2:2,1,0\n");
}

TEST(SvppIeeeClausesTest, SuspendingStmtsClearKilledSignalsInReadSet) {
  auto initial_reads_x = [](const char* name, const char* src) {
    auto design = svpp::frontend::CompileString(name, src);
    EXPECT_TRUE(design.has_value()) << name << ": " << design.error().Format();
    if (!design.has_value()) {
      return false;
    }
    const auto sig_x = design->FindSignal("top.x");
    EXPECT_TRUE(sig_x.has_value()) << name;
    if (!sig_x.has_value()) {
      return false;
    }
    for (const svpp::ir::SimProcess& proc : design->processes) {
      if (proc.kind == svpp::ir::SimProcessKind::kInitial) {
        for (svpp::SignalId r : proc.read_signals) {
          if (r == *sig_x) {
            return true;
          }
        }
      }
    }
    return false;
  };

  EXPECT_TRUE(initial_reads_x("susp_task_reads_after_delay.sv", R"sv(
    module top;
      logic [7:0] x, y;
      task automatic wait_and_read();
        #1;
        y = x;
      endtask
      initial begin
        x = 8'd5;
        wait_and_read();
      end
    endmodule
  )sv"));

  EXPECT_TRUE(initial_reads_x("wait_fork_clears_kill.sv", R"sv(
    module top;
      logic [7:0] x, y;
      initial begin
        fork
          #1;
        join_none
        x = 8'd1;
        wait fork;
        y = x;
      end
    endmodule
  )sv"));

  EXPECT_TRUE(initial_reads_x("sem_get_clears_kill.sv", R"sv(
    module top;
      logic [7:0] x, y;
      semaphore sem;
      initial begin
        sem = new(1);
        x = 8'd5;
        sem.get(1);
        y = x;
      end
    endmodule
  )sv"));

  EXPECT_TRUE(initial_reads_x("fork_join_clears_kill.sv", R"sv(
    module top;
      logic [7:0] x, y;
      initial begin
        x = 8'd1;
        fork
          x = 8'd2;
          y = x;
        join
      end
    endmodule
  )sv"));

  EXPECT_TRUE(initial_reads_x("local_class_start_clears_kill.sv", R"sv(
    module top;
      class Seq;
        task start();
          #1;
        endtask
      endclass
      logic [7:0] x, y;
      initial begin
        Seq s;
        s = new();
        x = 8'd5;
        s.start();
        y = x;
      end
    endmodule
  )sv"));

  EXPECT_TRUE(initial_reads_x("func_fork_join_none_reads_x.sv", R"sv(
    module top;
      logic [7:0] x, y;
      int r;
      function int spawn_reader();
        fork
          begin
            #1;
            y = x;
          end
        join_none
        return 1;
      endfunction
      initial begin
        x = 8'd5;
        r = spawn_reader();
      end
    endmodule
  )sv"));
}

}  // namespace
