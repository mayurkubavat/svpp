#include <gtest/gtest.h>

#include <string>

#include "svpp/frontend/lower.hpp"
#include "svpp/sim/kernel.hpp"

namespace {

svpp::Result<svpp::sim::RunResult> CompileAndRun(const std::string& src,
                                                 svpp::sim::RunOptions opts = {}) {
  auto design = svpp::frontend::CompileString("enum_parenless_method_test.sv", src);
  if (!design.has_value()) {
    return std::unexpected(design.error());
  }
  svpp::sim::Kernel kernel(*design, std::move(opts));
  return kernel.Run();
}

TEST(SvppEnumParenlessMethodTest, ModuleSignalAndLocalParenlessMethods) {
  constexpr const char* kSrc = R"sv(
    module top;
      typedef enum logic [3:0] {
        IDLE = 4'd0,
        RUN  = 4'd2,
        WAIT = 4'd5,
        DONE = 4'd9
      } state_e;

      state_e sig_st;

      initial begin
        automatic state_e loc_st;
        sig_st = sig_st.first;
        $display("sig:first=%0d:%s num=%0d last=%0d", sig_st, sig_st.name, sig_st.num, sig_st.last);
        sig_st = sig_st.next;
        $display("sig:next=%0d:%s", sig_st, sig_st.name);
        sig_st = sig_st.prev;
        $display("sig:prev=%0d:%s", sig_st, sig_st.name);
        sig_st = sig_st.prev;
        $display("sig:wrap_prev=%0d:%s", sig_st, sig_st.name);
        sig_st = sig_st.next;
        $display("sig:wrap_next=%0d:%s", sig_st, sig_st.name);

        loc_st = loc_st.last;
        $display("loc:last=%0d:%s num=%0d first=%0d", loc_st, loc_st.name, loc_st.num, loc_st.first);
        loc_st = loc_st.prev;
        $display("loc:prev=%0d:%s", loc_st, loc_st.name);
        loc_st = loc_st.next;
        $display("loc:next=%0d:%s", loc_st, loc_st.name);
        $finish;
      end
    endmodule
  )sv";

  const auto res = CompileAndRun(kSrc);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text,
            "sig:first=0:IDLE num=4 last=9\n"
            "sig:next=2:RUN\n"
            "sig:prev=0:IDLE\n"
            "sig:wrap_prev=9:DONE\n"
            "sig:wrap_next=0:IDLE\n"
            "loc:last=9:DONE num=4 first=0\n"
            "loc:prev=5:WAIT\n"
            "loc:next=9:DONE\n");
}

TEST(SvppEnumParenlessMethodTest, HeapObjectIdCollisionGuard) {
  constexpr const char* kSrc = R"sv(
    class Decoy;
      string name;
      int first;
      int last;
      int next;
      int prev;
      int num;
      function new(string n, int base);
        this.name = n;
        this.first = base + 1;
        this.last = base + 2;
        this.next = base + 3;
        this.prev = base + 4;
        this.num = base + 5;
      endfunction
    endclass

    module top;
      typedef enum int {
        ZERO  = 0,
        ONE   = 1,
        TWO   = 2,
        THREE = 3
      } code_e;

      code_e sig_code;

      initial begin
        automatic Decoy d1 = new("TRAP1", 100);
        automatic Decoy d2 = new("TRAP2", 200);
        automatic Decoy d3 = new("TRAP3", 300);
        automatic code_e loc_code = TWO;
        sig_code = ONE;

        // Verify live decoy heap objects are allocated and readable.
        $display("decoys=%s,%s,%s", d1.name, d2.name, d3.name);
        // Enum integer values 1 and 2 match live heap ObjectIds 1 and 2.
        $display("sig=%s f=%0d l=%0d nx=%0d pr=%0d num=%0d",
                 sig_code.name, sig_code.first, sig_code.last,
                 sig_code.next, sig_code.prev, sig_code.num);
        $display("loc=%s f=%0d l=%0d nx=%0d pr=%0d num=%0d",
                 loc_code.name, loc_code.first, loc_code.last,
                 loc_code.next, loc_code.prev, loc_code.num);
        $finish;
      end
    endmodule
  )sv";

  const auto res = CompileAndRun(kSrc);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text,
            "decoys=TRAP1,TRAP2,TRAP3\n"
            "sig=ONE f=0 l=3 nx=2 pr=0 num=4\n"
            "loc=TWO f=0 l=3 nx=3 pr=1 num=4\n");
}

TEST(SvppEnumParenlessMethodTest, ChainedParenlessAndMixedCalls) {
  constexpr const char* kSrc = R"sv(
    module top;
      typedef enum logic [2:0] {
        S0 = 3'd0,
        S1 = 3'd1,
        S2 = 3'd2,
        S3 = 3'd3
      } step_e;

      step_e st;

      initial begin
        st = S0;
        $display("next_name=%s", st.next.name);
        $display("first_next_name=%s", st.first.next.name);
        $display("last_prev_name=%s", st.last.prev.name);
        $display("next2_name=%s", st.next(2).name);
        $display("first_next2_prev_name=%s", st.first.next(2).prev.name);
        $display("next_name_paren=%s", st.next.name());
        $display("next_num=%0d", st.next.num);
        $finish;
      end
    endmodule
  )sv";

  const auto res = CompileAndRun(kSrc);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text,
            "next_name=S1\n"
            "first_next_name=S1\n"
            "last_prev_name=S2\n"
            "next2_name=S2\n"
            "first_next2_prev_name=S1\n"
            "next_name_paren=S1\n"
            "next_num=4\n");
}

TEST(SvppEnumParenlessMethodTest, ClassMemberChainedHandleAndVifEnumReads) {
  constexpr const char* kSrc = R"sv(
    typedef enum logic [3:0] {
      ST_INIT = 4'd1,
      ST_BUSY = 4'd2,
      ST_HOLD = 4'd4,
      ST_END  = 4'd8
    } fsm_e;

    interface state_if;
      fsm_e st;
    endinterface

    class Leaf;
      fsm_e st;
      function new(fsm_e s);
        this.st = s;
      endfunction
    endclass

    class Holder;
      Leaf b;
      virtual state_if vif;
      function new(Leaf leaf, virtual state_if v);
        this.b = leaf;
        this.vif = v;
      endfunction
      function string describe_this();
        return {this.b.st.name, "->", this.b.st.next.name, "|", this.vif.st.name};
      endfunction
    endclass

    module top;
      state_if u_if();
      virtual state_if vif;
      Holder a;

      initial begin
        automatic Leaf leaf = new(ST_INIT);
        vif = u_if;
        vif.st = ST_HOLD;
        a = new(leaf, vif);

        $display("leaf=%s next=%s", leaf.st.name, leaf.st.next.name);
        $display("chain=%s next=%s prev=%s", a.b.st.name, a.b.st.next.name, a.b.st.prev.name);
        $display("this=%s", a.describe_this());
        $display("vif=%s next=%s last=%s", vif.st.name, vif.st.next.name, vif.st.last.name);
        $display("obj_vif=%s prev=%s", a.vif.st.name, a.vif.st.prev.name);
        $finish;
      end
    endmodule
  )sv";

  const auto res = CompileAndRun(kSrc);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text,
            "leaf=ST_INIT next=ST_BUSY\n"
            "chain=ST_INIT next=ST_BUSY prev=ST_END\n"
            "this=ST_INIT->ST_BUSY|ST_HOLD\n"
            "vif=ST_HOLD next=ST_END last=ST_END\n"
            "obj_vif=ST_HOLD prev=ST_BUSY\n");
}

TEST(SvppEnumParenlessMethodTest, OutOfRangeEnumValues) {
  constexpr const char* kSrc = R"sv(
    module top;
      typedef enum logic [3:0] {
        A4 = 4'd1,
        B4 = 4'd3
      } four_e;

      typedef enum int {
        A2 = 10,
        B2 = 20
      } two_e;

      four_e e4;
      two_e e2;

      initial begin
        e4 = four_e'(4'd7);
        e2 = two_e'(99);
        $display("e4_empty=%0d e4_name=[%s] e4_next_is_x=%0d e4_prev_is_x=%0d e4_num=%0d",
                 (e4.name == ""), e4.name, (e4.next === 4'bxxxx), (e4.prev === 4'bxxxx), e4.num);
        $display("e2_empty=%0d e2_name=[%s] e2_next=%0d e2_prev=%0d e2_first=%0d e2_last=%0d",
                 (e2.name == ""), e2.name, e2.next, e2.prev, e2.first, e2.last);
        $finish;
      end
    endmodule
  )sv";

  const auto res = CompileAndRun(kSrc);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text,
            "e4_empty=1 e4_name=[] e4_next_is_x=1 e4_prev_is_x=1 e4_num=2\n"
            "e2_empty=1 e2_name=[] e2_next=0 e2_prev=0 e2_first=10 e2_last=20\n");
}

TEST(SvppEnumParenlessMethodTest, ParenlessAssignmentValidCasesAndExplicitCast) {
  constexpr const char* kSrc = R"sv(
    typedef enum int {
      S_IDLE = 1,
      S_RUN  = 2,
      S_WAIT = 3,
      S_DONE = 4
    } state_e;

    class FieldHolder;
      state_e num;
      state_e name;
      function new(state_e a, state_e b);
        this.num = a;
        this.name = b;
      endfunction
    endclass

    module top;
      state_e sig_e;

      initial begin
        automatic state_e loc_e;
        automatic FieldHolder h = new(S_RUN, S_WAIT);
        automatic int n_sig;
        automatic int n_loc;
        automatic string s_sig;
        automatic string s_loc;

        sig_e = sig_e.first;
        sig_e = sig_e.next;
        sig_e = sig_e.last;
        sig_e = sig_e.prev;
        n_sig = sig_e.num;
        s_sig = sig_e.name;

        loc_e = loc_e.first;
        loc_e = loc_e.next;
        n_loc = loc_e.num;
        s_loc = loc_e.name;

        // Explicit cast from paren-less `.num` and paren-ed `.num()` is legal (IEEE 1800 §6.19.4).
        sig_e = state_e'(sig_e.num);
        loc_e = state_e'(loc_e.num());

        // Class fields named `num` / `name` of enum type remain legal on enum RHS.
        $display("cast:sig=%s(%0d) loc=%s(%0d) n=%0d,%0d s=%s,%s",
                 sig_e.name, sig_e, loc_e.name, loc_e, n_sig, n_loc, s_sig, s_loc);
        sig_e = h.num;
        loc_e = h.name;
        $display("holder:sig=%s loc=%s", sig_e.name, loc_e.name);
        $finish;
      end
    endmodule
  )sv";

  const auto res = CompileAndRun(kSrc);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text,
            "cast:sig=S_DONE(4) loc=S_DONE(4) n=4,4 s=S_WAIT,S_RUN\n"
            "holder:sig=S_RUN loc=S_WAIT\n");
}

TEST(SvppEnumParenlessMethodTest, ParenlessNumAndNameRejectedOnEnumAssignment) {
  auto expect_compile_error = [](const char* label, const std::string& src) {
    const auto design = svpp::frontend::CompileString("enum_parenless_neg.sv", src);
    EXPECT_FALSE(design.has_value()) << "expected compile error for: " << label;
  };

  expect_compile_error("signal = signal.num", R"sv(
    module top;
      typedef enum int { A = 0, B = 1, C = 2 } state_e;
      state_e e;
      initial e = e.num;
    endmodule
  )sv");

  expect_compile_error("signal = signal.name", R"sv(
    module top;
      typedef enum int { A = 0, B = 1, C = 2 } state_e;
      state_e e;
      initial e = e.name;
    endmodule
  )sv");

  expect_compile_error("local = local.num", R"sv(
    module top;
      typedef enum int { A = 0, B = 1, C = 2 } state_e;
      initial begin
        automatic state_e e = A;
        e = e.num;
      end
    endmodule
  )sv");

  expect_compile_error("local = local.name", R"sv(
    module top;
      typedef enum int { A = 0, B = 1, C = 2 } state_e;
      initial begin
        automatic state_e e = A;
        e = e.name;
      end
    endmodule
  )sv");

  expect_compile_error("signal = signal.num()", R"sv(
    module top;
      typedef enum int { A = 0, B = 1, C = 2 } state_e;
      state_e e;
      initial e = e.num();
    endmodule
  )sv");

  expect_compile_error("signal = signal.name()", R"sv(
    module top;
      typedef enum int { A = 0, B = 1, C = 2 } state_e;
      state_e e;
      initial e = e.name();
    endmodule
  )sv");

  expect_compile_error("chained e = e.next.num", R"sv(
    module top;
      typedef enum int { A = 0, B = 1, C = 2 } state_e;
      state_e e;
      initial e = e.next.num;
    endmodule
  )sv");

  expect_compile_error("chained e = e.first.name", R"sv(
    module top;
      typedef enum int { A = 0, B = 1, C = 2 } state_e;
      state_e e;
      initial e = e.first.name;
    endmodule
  )sv");

  expect_compile_error("ternary e = cond ? e.first : e.num", R"sv(
    module top;
      typedef enum int { A = 0, B = 1, C = 2 } state_e;
      state_e e;
      bit cond;
      initial e = cond ? e.first : e.num;
    endmodule
  )sv");

  expect_compile_error("class member enum e = leaf.st.num", R"sv(
    typedef enum int { A = 0, B = 1 } state_e;
    class Leaf;
      state_e st;
    endclass
    module top;
      state_e e;
      initial begin
        automatic Leaf l = new();
        e = l.st.num;
      end
    endmodule
  )sv");

  expect_compile_error("vif enum e = vif.st.name", R"sv(
    typedef enum int { A = 0, B = 1 } state_e;
    interface st_if;
      state_e st;
    endinterface
    module top;
      st_if u_if();
      virtual st_if vif;
      state_e e;
      initial begin
        vif = u_if;
        e = vif.st.name;
      end
    endmodule
  )sv");

  expect_compile_error("cross-enum e1 = e2.first", R"sv(
    module top;
      typedef enum int { A = 0, B = 1 } e1_t;
      typedef enum int { X = 0, Y = 1 } e2_t;
      e1_t e1;
      e2_t e2;
      initial e1 = e2.first;
    endmodule
  )sv");
}

}  // namespace
