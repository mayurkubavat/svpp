#include <gtest/gtest.h>

#include <chrono>
#include <filesystem>
#include <fstream>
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

TEST(SvppTypesExprIeeeTest, SystemTypeAndUnboundedQueries) {
  const auto result = CompileAndRun(R"sv(
module top;
  parameter int limit = $;
  parameter int bounded = 45;
  bit [7:0] data;
  initial begin
    logic val;
    int i;
    $display("%s,%s,%s,%s", $typename(val), $typename(logic), $typename(i), $typename(data));
    $display("%0d,%0d,%0d", $isunbounded(limit), $isunbounded(bounded), $isunbounded(1));
  end
endmodule
)sv");
  ASSERT_TRUE(result) << result.error().Format();
  EXPECT_EQ(result->stdout_text, "logic,logic,int,bit [7:0]\n1,0,0\n");
}

TEST(SvppTypesExprIeeeTest, CoverageScopeQueriesValidateHierarchy) {
  const auto result = CompileAndRun(R"sv(
module child; endmodule
module top;
  child u();
  initial begin
    $display("%0d,%0d,%0d", $coverage_control(3,23,11,$root), $coverage_get_max(23,11,$root.top.u), $coverage_get(99,11,"top"));
    $display("%0d,%0d", $coverage_merge(20,"missing"), $coverage_save(21,"unavailable"));
  end
endmodule
)sv");
  ASSERT_TRUE(result) << result.error().Format();
  EXPECT_EQ(result->stdout_text, "0,0,-1\n-1,-1\n");
  EXPECT_FALSE(svpp::frontend::CompileString(
      "coverage_bad.sv",
      "module top; int n; initial n=$coverage_get(22,11,$root.top.absent); endmodule"));
}

TEST(SvppTypesExprIeeeTest, CoverageQueriesReadSelectedCodeMetrics) {
  const auto design = svpp::frontend::CompileString("metric.sv", R"sv(
module child; bit [1:0] value; endmodule
module top;
  child u();
  child v();
  initial begin
    $display("%0d,%0d,%0d", $coverage_control(3,23,11,$root), $coverage_get_max(23,11,$root.top.u), $coverage_get_max(23,10,"child"));
  end
endmodule
)sv");
  ASSERT_TRUE(design) << design.error().Format();
  svpp::sim::CodeCoverageCollector collector(*design);
  svpp::sim::Kernel kernel(*design);
  kernel.SetCodeCoverageCollector(&collector);
  const auto result = kernel.Run();
  ASSERT_TRUE(result) << result.error().Format();
  EXPECT_EQ(result->stdout_text, "1,4,8\n");
}

TEST(SvppTypesExprIeeeTest, SscanfCountsAndCommitsSuccessfulConversionsOnly) {
  const auto result = CompileAndRun(R"sv(
module top;
  string source = "1234";
  int global;
  initial begin
    int count, a, b;
    $sscanf(source, "%d", global);
    count = $sscanf("42,ff", "%d,%h", a, b);
    $display("%0d,%0d,%0d,%0d", global, count, a, b);
    count = $sscanf("17,q", "%d,%d", a, b);
    $display("%0d,%0d,%0d", count, a, b);
    count = $sscanf("invalid", "%d", a);
    $display("%0d,%0d", count, a);
    count = $sscanf("", "%d", a);
    $display("%0d,%0d", count, a);
  end
endmodule
)sv");
  ASSERT_TRUE(result) << result.error().Format();
  EXPECT_EQ(result->stdout_text, "1234,2,42,255\n1,17,255\n0,17\n-1,17\n");
}

TEST(SvppTypesExprIeeeTest, ScanPackedAndNativeStrings) {
  const auto result = CompileAndRun(R"sv(
module top;
  string global;
  initial begin
    int n;
    string local_text;
    reg [23:0] dst;
    logic [47:0] packed_input;
    logic [15:0] packed_fmt;
    n = $sscanf("abc foo bar", "%s %s %s", dst, local_text, global);
    $display("%0d,%h,%s,%s", n, dst, local_text, global);
    packed_input = "12345";
    packed_fmt = "%s";
    n = $sscanf(packed_input, packed_fmt, dst);
    $display("%0d,%h", n, dst);
    n = $sscanf("abcdef", "%3s%2s", local_text, dst);
    $display("%0d,%s,%h", n, local_text, dst);
    n = $sscanf(16'hxxxx, "%s", dst);
    $display("%0d,%h", n, dst);
  end
endmodule
)sv");
  ASSERT_TRUE(result) << result.error().Format();
  EXPECT_EQ(result->stdout_text, "3,616263,foo,bar\n1,333435\n2,abc,006465\n-1,006465\n");
}

TEST(SvppTypesExprIeeeTest, ScanFourStateAndWideIntegers) {
  const auto result = CompileAndRun(R"sv(
module top;
  initial begin
    int n;
    logic [7:0] d, b, o, h;
    logic [79:0] wide;
    n = $sscanf("X 1x0? 7z fx", "%d %b %o %h", d, b, o, h);
    $display("%0d,%0d,%0d,%0d,%0d", n, d===8'hxx, b===8'b00001x0z, o===8'b00111zzz, h===8'hfx);
    n = $sscanf("? Z 1234_5678_9abc_def0_1234", "%d %d %h", d, b, wide);
    $display("%0d,%0d,%0d,%0d", n, d===8'hzz, b===8'hzz, wide===80'h123456789abcdef01234);
    n = $sscanf("1208925819614629174706175", "%d", wide);
    $display("%0d,%0d", n, wide === '1);
    n = $sscanf("1234", "%u", d);
    $display("%0d,%0d", n, d===8'hzz);
  end
endmodule
)sv");
  ASSERT_TRUE(result) << result.error().Format();
  EXPECT_EQ(result->stdout_text, "4,1,1,1,1\n3,1,1,1\n1,1\n0,1\n");
}

TEST(SvppTypesExprIeeeTest, FscanfBoundsStorageAndKeepsPackedSuffix) {
  const auto dir =
      std::filesystem::temp_directory_path() /
      ("svpp_scan_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
  ASSERT_TRUE(std::filesystem::create_directory(dir));
  {
    std::ofstream data(dir / "long.txt");
    data << std::string(1'048'576u, 'a') << "xyz";
  }
  svpp::sim::RunOptions opts;
  opts.work_dir = dir;
  const auto result = CompileAndRun(R"sv(
module top;
  initial begin
    int fd, rc;
    string word;
    logic [23:0] suffix;
    word="unchanged";
    fd=$fopen("long.txt", "r");
    rc=$fscanf(fd,"%99999999999999999999s",word);
    $display("%0d,%s", rc, word);
    $rewind(fd);
    rc=$fscanf(fd,"%s",suffix);
    $display("%0d,%h",rc,suffix);
    $fclose(fd);
  end
endmodule
)sv",
                                    opts);
  std::filesystem::remove(dir / "long.txt");
  std::filesystem::remove(dir);
  ASSERT_TRUE(result) << result.error().Format();
  EXPECT_EQ(result->stdout_text, "0,unchanged\n1,78797a\n");
}

TEST(SvppTypesExprIeeeTest, FilePositionPushbackAndInvalidDescriptors) {
  const auto dir =
      std::filesystem::temp_directory_path() /
      ("svpp_io_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
  ASSERT_TRUE(std::filesystem::create_directory(dir));
  svpp::sim::RunOptions opts;
  opts.work_dir = dir;
  constexpr auto source = R"sv(
module top;
  initial begin
    int fd, c, rc;
    fd = $fopen("positions.dat","w");
    $fseek(fd,12,0);
    $display("%0d,%0d,%0d", $ftell(fd), $ungetc(42,fd), $fgetc(fd));
    $rewind(fd);
    $display("%0d,%0d", $ftell(fd), $fseek(fd,0,3));
    $fwrite(fd,"AB");
    $fclose(fd);
    fd = $fopen("positions.dat","r");
    c = $fgetc(fd);
    rc = $ungetc(123,fd);
    $display("%0d,%0d,%0d", c,rc,$ftell(fd));
    c = $fgetc(fd);
    $display("%0d,%0d", c,$fgetc(fd));
    rc = $fseek(fd,-1,2);
    $display("%0d,%0d",rc,$fgetc(fd));
    $rewind(fd);
    c = $fgetc(fd);
    $ungetc(55,fd);
    rc = $fscanf(fd,"%d",c);
    $display("%0d,%0d,%0d",rc,c,$ftell(fd));
    c = $fgetc(fd);
    $ungetc(67,fd);
    rc = $fscanf(fd,"%d",c);
    $display("%0d,%0d,%0d",rc,c,$fgetc(fd));
    $fclose(fd);
    $display("%0d,%0d,%0d",$ftell(fd),$fseek(fd,0,0),$ungetc(3,fd));
  end
endmodule
)sv";
  const auto result = CompileAndRun(source, opts);
  std::filesystem::remove(dir / "positions.dat");
  opts.allow_sv_file_io = false;
  EXPECT_FALSE(CompileAndRun(source, opts));
  EXPECT_FALSE(std::filesystem::exists(dir / "positions.dat"));
  std::filesystem::remove(dir);
  ASSERT_TRUE(result) << result.error().Format();
  EXPECT_EQ(result->stdout_text,
            "12,-1,-1\n0,-1\n65,0,0\n123,66\n0,66\n1,7,1\n0,66,67\n-1,-1,-1\n");
}

TEST(SvppTypesExprIeeeTest, EnumLiteralSizeAndUnknownMembers) {
  for (const auto* source : {
           "module top; enum logic [2:0] {a=4'h2} x; endmodule",
           "module top; typedef enum logic [2:0] {a=2'h2} e; endmodule",
           "module top; enum bit [1:0] {a=0, b=2'bxx} x; endmodule",
           "module top; initial begin enum bit [1:0] {a=0,b=2'bxx} x; end endmodule",
           "module top; initial begin typedef enum logic [2:0] {a=4'h1} e; end endmodule",
           "module top; typedef enum {a,b} e; initial begin static e x = 1; end endmodule",
           "module top; typedef enum {a,b} e; e x = 1; endmodule",
           "module top; enum {a='z} x; endmodule",
           "module top; enum integer {a=0, b={32{1'bx}}, c} x; endmodule",
           "module top; typedef enum logic [2:0] {a=3'bz01, b} e; endmodule",
       }) {
    SCOPED_TRACE(source);
    const auto design = svpp::frontend::CompileString("enum_member.sv", source);
    ASSERT_FALSE(design.has_value());
    EXPECT_NE(design.error().Format().find("§6.19"), std::string::npos);
  }
}

TEST(SvppTypesExprIeeeTest, EnumRejectsImplicitNumericAssignments) {
  for (const auto* statement :
       {"x = 1;", "x <= 1;", "x += 1;", "x = a + 1;", "x = n;", "x = x.num();", "x = n[1];",
        "x = other;", "x = int'(1);", "x = f'(1);", "x = 1 ? a : 1;", "x++;", "n = ++x;",
        "n = (x = 1);"}) {
    SCOPED_TRACE(statement);
    const std::string prefix =
        "module top; typedef enum {a,b} e; typedef enum {c,d} f; "
        "initial begin e x; f other; int n; x = a; ";
    const auto design =
        svpp::frontend::CompileString("enum_write.sv", prefix + statement + " end endmodule");
    ASSERT_FALSE(design.has_value());
    EXPECT_NE(design.error().Format().find("assignment to an enum"), std::string::npos);
  }
}

TEST(SvppTypesExprIeeeTest, EnumKeepsLegalCastsValuesAndFourStateMembers) {
  const auto result = CompileAndRun(R"sv(
module top;
  localparam int N = 3;
  typedef enum logic [N-1:0] {a=0, b=3'h2, c='x, d=3'd4} color;
  enum integer {idle, unknown={32{1'bx}}, running=1} state;
  enum bit [2:0] {lo='0, mid='h2, hi='1} other;
  color x;
  color colors[2];
  bit shadow;
  initial begin
    static color shadow;
    color y;
    shadow = a;
    x = shadow;
    colors[0] = a;
    x = colors[0];
    y = x;
    x = (y == a) ? b : d;
    y = color'(x+2);
    $display("enum=%0d,%0d", x, y);
  end
endmodule
)sv");
  ASSERT_TRUE(result.has_value()) << result.error().Format();
  EXPECT_EQ(result->stdout_text, "enum=2,4\n");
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

TEST(SvppTypesExprIeeeTest, UnpackedCollectionInitializersRunBeforeInitialBlocks) {
  constexpr const char* kSrc = R"sv(
    module top;
      int a[] = {3, 1, 2};
      string words[] = {"red", "blue", "red"};
      int q[$] = '{7, 8};
      int hits[$];
      initial begin
        a.sort();
        hits = words.find_index with (item == "red");
        $display("a=%0d:%0d,%0d,%0d sum=%0d", a.size(), a[0], a[1], a[2], a.sum());
        $display("hits=%0d:%0d,%0d q=%0d:%0d,%0d", hits.size(), hits[0], hits[1],
                 q.size(), q[0], q[1]);
        $finish;
      end
    endmodule
  )sv";

  const auto res = CompileAndRun(kSrc);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text,
            "a=3:1,2,3 sum=6\n"
            "hits=2:0,2 q=2:7,8\n");
}

TEST(SvppTypesExprIeeeTest, LocalCollectionConcatenationSpreadsAndPreservesPackedValues) {
  constexpr const char* kSrc = R"sv(
    module top;
      initial begin
        automatic int a[] = {1, 2};
        automatic int q[$] = {3, 4};
        bit [7:0] packed_value;
        packed_value = {4'ha, 4'h5};
        q = {0, a, q, 5};
        a = {q[1], q[3]};
        $display("q=%0d:%0d,%0d,%0d,%0d,%0d,%0d", q.size(), q[0], q[1], q[2], q[3], q[4], q[5]);
        $display("a=%0d:%0d,%0d packed=%0d", a.size(), a[0], a[1], packed_value);
        $finish;
      end
    endmodule
  )sv";

  const auto res = CompileAndRun(kSrc);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text,
            "q=6:0,1,2,3,4,5\n"
            "a=2:1,3 packed=165\n");
}

TEST(SvppTypesExprIeeeTest, AutomaticFunctionInitializesCollectionsOnEachCall) {
  constexpr const char* kSrc = R"sv(
    module top;
      function automatic int pick(int x);
        int a[] = {x, x + 1};
        int q[$] = '{2, 3};
        return a.size() + a[1] + q[0];
      endfunction
      initial begin
        $display("%0d %0d", pick(11), pick(21));
        $finish;
      end
    endmodule
  )sv";
  const auto res = CompileAndRun(kSrc);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text, "16 26\n");
}

TEST(SvppTypesExprIeeeTest, CollectionFieldConcatenationUsesDeclaredElementWidth) {
  constexpr const char* kSrc = R"sv(
    module top;
      class C;
        logic [63:0] q[$];
      endclass
      C o;
      initial begin
        o = new;
        o.q = {64'h123456789abcd, 64'habc};
        $display("%0d %h %h", o.q.size(), o.q[0], o.q[1]);
        $finish;
      end
    endmodule
  )sv";
  const auto res = CompileAndRun(kSrc);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text, "2 000123456789abcd 0000000000000abc\n");
}

TEST(SvppTypesExprIeeeTest, BareCollectionCallsReturnAndMutateExactlyOnce) {
  constexpr const char* kSrc = R"sv(
    module top;
      int q[$];
      int a[];
      int aa[int];
      int first, last;
      initial begin
        q = '{11, 22, 33, 44, 55};
        a = '{1, 2};
        aa[1] = 7;
        first = q.pop_front;
        last = q.pop_back;
        q.pop_front;
        q.pop_back;
        $display("first=%0d last=%0d remaining=%0d:%0d", first, last, q.size(), q[0]);
        q.delete;
        a.delete;
        aa.delete;
        $display("sizes=%0d,%0d,%0d", q.size(), a.size(), aa.num());
        $finish;
      end
    endmodule
  )sv";

  const auto res = CompileAndRun(kSrc);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text,
            "first=11 last=55 remaining=1:33\n"
            "sizes=0,0,0\n");
}

TEST(SvppTypesExprIeeeTest, BareQueueMethodNamesRemainReadableStructFields) {
  constexpr const char* kSrc = R"sv(
    module top;
      typedef struct packed { logic pop_front; logic pop_back; } pair_t;
      function automatic bit peek(const ref pair_t p);
        return p.pop_front && !p.pop_back;
      endfunction
      pair_t p;
      initial begin
        p = 2'b10;
        $display("peek=%0d", peek(p));
        $finish;
      end
    endmodule
  )sv";
  const auto res = CompileAndRun(kSrc);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text, "peek=1\n");
}

TEST(SvppTypesExprIeeeTest, BareQueuePopRejectsConstRef) {
  constexpr const char* kSrc = R"sv(
    module top;
      function automatic int take(const ref int q[$]);
        return q.pop_front;
      endfunction
      int q[$];
      initial $display("%0d", take(q));
    endmodule
  )sv";
  const auto res = svpp::frontend::CompileString("const_ref_bare_pop.sv", kSrc);
  ASSERT_FALSE(res.has_value());
  EXPECT_NE(res.error().Format().find("const ref"), std::string::npos);
}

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

// =============================================================================
// 8. Multi-Dimensional Unpacked Array Fields Inside Unpacked Structs
// =============================================================================

TEST(SvppTypesExprIeeeTest, MultiDimUnpackedArrayFieldsInUnpackedStructs) {
  constexpr const char* kSrc = R"sv(
    typedef struct {
      bit [7:0] y;
    } leaf_s;

    typedef struct {
      bit [7:0] id;
      bit flag;
      leaf_s sub;
    } node_s;

    typedef struct {
      bit present[2][2];
      node_s attr[2][2];
    } topo_s;

    typedef struct {
      bit [7:0] grid[1:0][3:2];
      logic [3:0] status[2][2];
    } bounds_s;

    typedef struct {
      bit mask[2][2];
      bit [7:0] tag;
    } inner_s;

    typedef struct {
      inner_s nested;
      inner_s lanes[2];
    } outer_s;

    class TopoHolder;
      topo_s topo;

      function void set_attr(int r, int c, bit [7:0] id_v, bit fl_v, bit [7:0] y_v);
        topo.attr[r][c].id = id_v;
        topo.attr[r][c].flag = fl_v;
        topo.attr[r][c].sub.y = y_v;
      endfunction

      function bit [7:0] get_sub_y(int r, int c);
        return topo.attr[r][c].sub.y;
      endfunction
    endclass

    module top;
      topo_s mod_topo;
      bounds_s mod_b;

      initial begin
        TopoHolder cfg;
        topo_s loc_topo;
        outer_s loc_outer;
        int r, c;
        int sum_id, sum_y, cnt_p;
        bit oob2;
        logic [3:0] oob4;

        // 1. Class field: constant & dynamic reads/writes on 2D scalar + nested struct arrays.
        cfg = new();
        cfg.topo.present[0][0] = 1'b1;
        cfg.topo.present[0][1] = 1'b0;
        cfg.topo.present[1][0] = 1'b0;
        cfg.topo.present[1][1] = 1'b1;
        for (r = 0; r < 2; r = r + 1) begin
          for (c = 0; c < 2; c = c + 1) begin
            cfg.set_attr(r, c, 8'h10 + r * 8'h10 + c, (r == c), 8'hA0 + r * 4 + c);
          end
        end
        cfg.topo.attr[0][1].flag = 1'b1;
        cfg.topo.attr[1][0].sub.y = 8'hEE;
        $display("cls_p=%0d,%0d,%0d,%0d",
                 cfg.topo.present[0][0], cfg.topo.present[0][1],
                 cfg.topo.present[1][0], cfg.topo.present[1][1]);
        sum_id = 0;
        sum_y = 0;
        for (r = 0; r < 2; r = r + 1) begin
          for (c = 0; c < 2; c = c + 1) begin
            sum_id = sum_id + cfg.topo.attr[r][c].id;
            sum_y = sum_y + cfg.get_sub_y(r, c);
          end
        end
        $display("cls_a=%h,%0d,%h,%h sum=%0d,%0d",
                 cfg.topo.attr[0][1].id, cfg.topo.attr[0][1].flag,
                 cfg.topo.attr[1][0].sub.y, cfg.topo.attr[1][1].id,
                 sum_id, sum_y);

        // 2. Procedural local variable: nested assignment patterns + dynamic loops.
        loc_topo = '{
          present: '{ '{1'b1, 1'b0}, '{1'b0, 1'b1} },
          attr: '{
            '{ '{id: 8'h01, flag: 1'b1, sub: '{y: 8'h11}},
               '{id: 8'h02, flag: 1'b0, sub: '{y: 8'h12}} },
            '{ '{id: 8'h03, flag: 1'b0, sub: '{y: 8'h21}},
               '{id: 8'h04, flag: 1'b1, sub: '{y: 8'h22}} }
          }
        };
        cnt_p = 0;
        for (r = 0; r < 2; r = r + 1) begin
          for (c = 0; c < 2; c = c + 1) begin
            cnt_p = cnt_p + loc_topo.present[r][c];
            loc_topo.attr[r][c].id = loc_topo.attr[r][c].id + 8'h10;
          end
        end
        $display("loc=%0d,%h,%0d,%h,%h",
                 cnt_p, loc_topo.attr[0][0].id, loc_topo.attr[0][1].flag,
                 loc_topo.attr[1][0].sub.y, loc_topo.attr[1][1].id);

        // 3. Module-level signal: default fills, descending/non-zero bounds [1:0][3:2], and OOB.
        mod_topo = '{
          present: '{default: 1'b1},
          attr: '{default: '{id: 8'h5A, flag: 1'b1, sub: '{y: 8'h3C}}}
        };
        mod_topo.present[1][0] = 1'b0;
        mod_topo.attr[1][1].sub.y = 8'h99;
        $display("mod=%0d,%0d,%h,%h",
                 mod_topo.present[0][0], mod_topo.present[1][0],
                 mod_topo.attr[0][1].id, mod_topo.attr[1][1].sub.y);

        mod_b = '{
          grid: '{ '{8'hA0, 8'hA1}, '{8'hB0, 8'hB1} },
          status: '{ '{4'h1, 4'h2}, '{4'h3, 4'h4} }
        };
        $display("bnd_init=%h,%h,%h,%h",
                 mod_b.grid[1][3], mod_b.grid[1][2],
                 mod_b.grid[0][3], mod_b.grid[0][2]);
        for (r = 1; r >= 0; r = r - 1) begin
          for (c = 3; c >= 2; c = c - 1) begin
            mod_b.grid[r][c] = mod_b.grid[r][c] + 8'h01;
          end
        end
        $display("bnd_dyn=%h,%h,%h,%h",
                 mod_b.grid[1][3], mod_b.grid[1][2],
                 mod_b.grid[0][3], mod_b.grid[0][2]);

        // 4. OOB read/write guards (including aliasing OOB [0][2] on [2][2]!).
        r = 0;
        c = 2;
        oob2 = mod_topo.present[r][c];
        oob4 = mod_b.status[r][c];
        mod_topo.present[r][c] = 1'b1;
        mod_topo.present[0][2] = 1'b1;
        mod_b.status[r][c] = 4'hF;
        $display("oob=%0d,%b,%0d,%h",
                 oob2, oob4, mod_topo.present[1][0], mod_b.status[1][0]);

        // 5. Recursive nested unpacked structs + block-static struct array with 2D array field.
        loc_outer.nested.mask[0][1] = 1'b1;
        loc_outer.nested.tag = 8'h77;
        loc_outer.lanes[1].mask[1][0] = 1'b1;
        loc_outer.lanes[1].tag = 8'h88;
        $display("nest=%0d,%0d,%h,%0d,%h",
                 loc_outer.nested.mask[0][0], loc_outer.nested.mask[0][1],
                 loc_outer.nested.tag, loc_outer.lanes[1].mask[1][0],
                 loc_outer.lanes[1].tag);

        begin
          static inner_s blk_arr[2];
          blk_arr[0].mask[1][1] = 1'b1;
          blk_arr[1].mask[0][1] = 1'b1;
          blk_arr[1].tag = 8'hC3;
          $display("blk=%0d,%0d,%0d,%h",
                   blk_arr[0].mask[1][1], blk_arr[0].mask[0][0],
                   blk_arr[1].mask[0][1], blk_arr[1].tag);
        end
        $finish;
      end
    endmodule
  )sv";

  const auto res = CompileAndRun(kSrc);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text,
            "cls_p=1,0,0,1\n"
            "cls_a=11,1,ee,21 sum=98,724\n"
            "loc=2,11,0,21,14\n"
            "mod=1,0,5a,99\n"
            "bnd_init=a0,a1,b0,b1\n"
            "bnd_dyn=a1,a2,b1,b2\n"
            "oob=0,xxxx,0,3\n"
            "nest=0,1,77,1,88\n"
            "blk=1,0,1,c3\n");
}

TEST(SvppTypesExprIeeeTest, UnpackedStructWith1dPackedMultiBitArraysAndDefaultPatterns) {
  constexpr const char* kSrc = R"sv(
    typedef struct {
      int [3:0] arr[4];
      int tail;
    } s1_t;

    typedef struct packed {
      logic [7:0] a;
    } p_t;

    typedef struct {
      p_t [3:0] arr[4];
      logic [7:0] tail;
    } s2_t;

    typedef struct {
      int a;
      int b;
    } sub_t;

    typedef struct {
      sub_t attr[2][3];
    } pat23_t;

    typedef struct {
      sub_t attr[2][2];
    } pat22_t;

    module top;
      s1_t mod_s1;
      s2_t mod_s2;

      initial begin
        s1_t loc_s1;
        s2_t loc_s2;
        pat23_t p23_keyed, p23_pos;
        pat22_t p22_pos;
        int i, j;
        int sum1, sum2, ok_p;

        // 1. `int [3:0] arr[4]` + `tail` (1D packed array of multi-bit type inside unpacked array).
        mod_s1.tail = 32'h5A5A_1234;
        loc_s1.tail = 32'h00FF_EE01;
        for (i = 0; i < 4; i = i + 1) begin
          for (j = 0; j < 4; j = j + 1) begin
            mod_s1.arr[i][j] = i * 100 + j;
            loc_s1.arr[i][j] = 1000 + i * 10 + j;
          end
        end
        sum1 = 0;
        for (i = 0; i < 4; i = i + 1) begin
          for (j = 0; j < 4; j = j + 1) begin
            sum1 = sum1 + mod_s1.arr[i][j];
          end
        end
        $display("s1=%0d,%0d,%h,%0d,%h",
                 sum1, mod_s1.arr[3][2], mod_s1.tail, loc_s1.arr[2][3], loc_s1.tail);

        // 2. `p_t [3:0] arr[4]` + `tail` (1D packed array of packed struct inside unpacked array).
        mod_s2.tail = 8'hC7;
        loc_s2.tail = 8'h3B;
        for (i = 0; i < 4; i = i + 1) begin
          for (j = 0; j < 4; j = j + 1) begin
            mod_s2.arr[i][j] = i * 16 + j;
            loc_s2.arr[i][j] = 8'h80 + i * 4 + j;
          end
        end
        sum2 = 0;
        for (i = 0; i < 4; i = i + 1) begin
          for (j = 0; j < 4; j = j + 1) begin
            sum2 = sum2 + mod_s2.arr[i][j];
          end
        end
        $display("s2=%0d,%h,%h,%h,%h",
                 sum2, mod_s2.arr[3][2], mod_s2.tail, loc_s2.arr[2][1], loc_s2.tail);

        // 3. `default:` nested struct patterns on `sub_t attr[2][3]` and `sub_t attr[2][2]`.
        p23_keyed = '{attr: '{default: '{default: 0, a: 5}}};
        p23_pos   = '{attr: '{default: '{10, 20}}};
        p22_pos   = '{attr: '{default: '{10, 20}}};
        ok_p = 1;
        for (i = 0; i < 2; i = i + 1) begin
          for (j = 0; j < 3; j = j + 1) begin
            if (p23_keyed.attr[i][j].a != 5 || p23_keyed.attr[i][j].b != 0) ok_p = 0;
            if (p23_pos.attr[i][j].a != 10 || p23_pos.attr[i][j].b != 20) ok_p = 0;
          end
          for (j = 0; j < 2; j = j + 1) begin
            if (p22_pos.attr[i][j].a != 10 || p22_pos.attr[i][j].b != 20) ok_p = 0;
          end
        end
        // 4. Non-zero scalar `default:` distribution to every struct field (`'{default: 5}` and
        //    `'{default: '{default: 5}}`).
        begin
          automatic pat23_t p23_s1 = '{attr: '{default: 5}};
          automatic pat23_t p23_s2 = '{attr: '{default: '{default: 5}}};
          for (i = 0; i < 2; i = i + 1) begin
            for (j = 0; j < 3; j = j + 1) begin
              if (p23_s1.attr[i][j].a != 5 || p23_s1.attr[i][j].b != 5) ok_p = 0;
              if (p23_s2.attr[i][j].a != 5 || p23_s2.attr[i][j].b != 5) ok_p = 0;
            end
          end
        end
        $display("pats=%0d,%0d,%0d,%0d,%0d",
                 ok_p, p23_keyed.attr[1][2].a, p23_keyed.attr[1][2].b,
                 p23_pos.attr[1][2].b, p22_pos.attr[1][1].a);
        $finish;
      end
    endmodule
  )sv";

  const auto res = CompileAndRun(kSrc);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text,
            "s1=2424,302,5a5a1234,1023,00ffee01\n"
            "s2=408,32,c7,89,3b\n"
            "pats=1,5,0,20,10\n");
}

TEST(SvppTypesExprIeeeTest, StructArrayDynamicIndexEvaluatesStrictlyOnce) {
  constexpr const char* kSrc = R"sv(
    typedef struct {
      int arr[4];
      logic [7:0] arr4[4];
    } idx_s;

    module top;
      idx_s s;
      int calls;
      int oob_calls;

      function automatic int next_idx();
        int cur = calls;
        calls = calls + 1;
        return cur;
      endfunction

      function automatic int oob_idx();
        oob_calls = oob_calls + 1;
        return 7;
      endfunction

      initial begin
        int i, v0, v1, v2, voob;
        logic [7:0] voob4;
        calls = 0;
        oob_calls = 0;

        // 1. Side-effecting write (`i++` and `next_idx()`): must execute strictly once each.
        i = 0;
        s.arr[i++] = 10;
        s.arr[i++] = 20;
        s.arr[i++] = 30;
        s.arr[i++] = 40;
        $display("wr_i=%0d elems=%0d,%0d,%0d,%0d", i, s.arr[0], s.arr[1], s.arr[2], s.arr[3]);

        // 2. Side-effecting read (`next_idx()`): counter increments strictly once per read.
        v0 = s.arr[next_idx()];
        v1 = s.arr[next_idx()];
        $display("rd_calls=%0d vals=%0d,%0d", calls, v0, v1);

        // 3. Nested dynamic index (`s.arr[s.arr[s.arr[i]]]`) without exponential blowup.
        s.arr[0] = 2;
        s.arr[1] = 3;
        s.arr[2] = 1;
        s.arr[3] = 99;
        i = 0;
        v2 = s.arr[s.arr[s.arr[i]]];
        $display("nested=%0d,%0d", v2, s.arr[s.arr[s.arr[s.arr[i]]]]);

        // 4. Out-of-bounds side-effecting read & write: side effect runs once, OOB preserved.
        s.arr4[0] = 8'hAA;
        s.arr4[1] = 8'hBB;
        s.arr4[2] = 8'hCC;
        s.arr4[3] = 8'hDD;
        voob = s.arr[oob_idx()];
        voob4 = s.arr4[oob_idx()];
        s.arr[oob_idx()] = 777;
        s.arr4[oob_idx()] = 8'hFF;
        $display("oob_calls=%0d voob=%0d voob4=%b intact=%0d,%h",
                 oob_calls, voob, voob4, s.arr[3], s.arr4[3]);
        $finish;
      end
    endmodule
  )sv";

  const auto res = CompileAndRun(kSrc);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text,
            "wr_i=4 elems=10,20,30,40\n"
            "rd_calls=2 vals=10,20\n"
            "nested=3,99\n"
            "oob_calls=4 voob=0 voob4=xxxxxxxx intact=99,dd\n");
}

TEST(SvppTypesExprIeeeTest, StructArrayDynamicIndexInWaitStrobeMonitorWithForceAssign) {
  constexpr const char* kSrc = R"sv(
    typedef struct {
      int arr[4];
    } box_s;

    module top;
      box_s s;
      int idx;
      int q_asgn;
      int q_force;

      initial begin
        s.arr[0] = 10;
        s.arr[1] = 20;
        s.arr[2] = 30;
        s.arr[3] = 40;
        idx = 1;

        // 1. Array `with` locator clause reading dynamic `s.arr[item]`.
        begin
          automatic int q[$] = '{0, 1, 2, 3};
          automatic int found[$];
          found = q.find(x) with (s.arr[x] == 30);
          $display("with=%0d,%0d", found.size(), found[0]);
        end

        // 2. Procedural `assign` and `force` driven by dynamic `s.arr[idx]`.
        assign q_asgn = s.arr[idx];
        force q_force = s.arr[idx];
        $display("fa0=%0d,%0d", q_asgn, q_force);
        idx = 2;
        #1;
        $display("fa1=%0d,%0d", q_asgn, q_force);
        release q_force;
        deassign q_asgn;

        // 3. Deferred `assert #0` with dynamic `s.arr[idx]` in condition and action display.
        assert #0 (s.arr[idx] == 30) $display("def=%0d", s.arr[idx]);

        // 4. `$strobe` and `$monitor` reading dynamic `s.arr[idx]`.
        $monitor("mon=%0d", s.arr[idx]);
        $strobe("str=%0d", s.arr[idx]);

        // 5. `wait(s.arr[idx] == 40)` woken from a concurrent thread.
        fork
          begin
            #5;
            idx = 3;
          end
          begin
            wait (s.arr[idx] == 40);
            $display("woke=%0d", s.arr[idx]);
          end
        join
        #1;
        $finish;
      end
    endmodule
  )sv";

  const auto res = CompileAndRun(kSrc);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text,
            "with=1,2\n"
            "fa0=20,20\n"
            "fa1=30,30\n"
            "def=30\n"
            "str=30\n"
            "mon=30\n"
            "woke=40\n"
            "mon=40\n");
}

TEST(SvppTypesExprIeeeTest, PackedStructAndNestedStructTypedDefaultsInUnpackedStructArrays) {
  constexpr const char* kSrc = R"sv(
    typedef struct packed {
      logic [7:0] hi;
      logic [7:0] lo;
    } pkt_t;

    typedef struct {
      pkt_t arr[2];
    } box_t;

    typedef struct {
      pkt_t p;
      int k;
    } wrap_t;

    typedef struct {
      wrap_t arr[2];
    } wbox_t;

    typedef struct {
      logic [7:0] x;
      logic [7:0] y;
    } inner_t;

    typedef struct {
      inner_t a;
      inner_t b;
    } outer_t;

    typedef struct {
      outer_t arr[2];
    } obox_t;

    module top;
      initial begin
        automatic box_t bx = '{arr: '{default: 16'h1234}};
        automatic wbox_t wb = '{arr: '{default: 16'h1234}};
        automatic inner_t sub_var = '{8'h12, 8'h34};
        automatic outer_t o;
        automatic obox_t ob1, ob2;

        o.a = '{8'h56, 8'h78};
        o.b = '{8'h9A, 8'hBC};
        ob1 = '{arr: '{default: sub_var}};
        ob2 = '{arr: '{default: o.a}};

        $display("pkt=%h,%h", bx.arr[0], bx.arr[1]);
        $display("wrap=%h,%h,%h,%h", wb.arr[0].p, wb.arr[0].k, wb.arr[1].p, wb.arr[1].k);
        $display("sub=%h,%h,%h,%h",
                 ob1.arr[0].a.x, ob1.arr[0].a.y, ob1.arr[1].b.x, ob1.arr[1].b.y);
        $display("mem=%h,%h,%h,%h",
                 ob2.arr[0].a.x, ob2.arr[0].a.y, ob2.arr[1].b.x, ob2.arr[1].b.y);
        $finish;
      end
    endmodule
  )sv";

  const auto res = CompileAndRun(kSrc);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text,
            "pkt=1234,1234\n"
            "wrap=1234,00001234,1234,00001234\n"
            "sub=12,34,12,34\n"
            "mem=56,78,56,78\n");
}

TEST(SvppTypesExprIeeeTest, ConcurrentSvaAndMatchItemWithStructArrayIndex) {
  static constexpr const char* kSrc = R"sv(
    typedef struct {
      int arr[4];
    } s_t;

    module top;
      bit clk = 0;
      s_t s;
      int idx;
      int logged = 0;
      int log_calls = 0;

      function automatic void log_val(int v);
        logged = v;
        log_calls = log_calls + 1;
      endfunction

      assert property (@(posedge clk) disable iff (s.arr[idx] == 0) s.arr[idx] == 20);
      assert property (@(posedge clk) disable iff (s.arr[idx] == 0) (1, log_val(s.arr[idx])));

      initial begin
        s.arr[0] = 0;
        s.arr[1] = 20;
        s.arr[2] = 99;
        s.arr[3] = 0;

        // Cycle 1: disabled via `disable iff (s.arr[0] == 0)`.
        idx = 0;
        #5 clk = 1;
        #5 clk = 0;

        // Cycle 2: active with `s.arr[1] == 20` -> assertion passes and `log_val(20)` runs.
        idx = 1;
        #5 clk = 1;
        #5 clk = 0;

        $display("logged=%0d,calls=%0d", logged, log_calls);
        $finish;
      end
    endmodule
  )sv";

  const auto res = CompileAndRun(kSrc);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->assertions_failed, 0u);
  EXPECT_EQ(res->stdout_text, "logged=20,calls=1\n");
}

TEST(SvppTypesExprIeeeTest, ContinuousAssignFixedUnpackedArraysAndPatterns) {
  static constexpr const char* kSrc = R"sv(
    module top;
      logic [7:0] src_arr[0:3];
      logic [7:0] dst_arr[0:3];
      wire  [7:0] wire_dst[0:3];
      logic [7:0] slice_dst[0:3];
      logic [7:0] pat_dst[0:3];
      logic [7:0] def_dst[0:3];
      logic [7:0] mat_dst[0:1][0:1];
      logic [7:0] mat_copy[0:1][0:1];
      logic [7:0] a, b, dval;

      assign dst_arr = src_arr;
      assign wire_dst = src_arr;
      assign slice_dst[1:2] = src_arr[0:1];
      assign pat_dst = '{a, b, 8'hAA, 8'h55};
      assign def_dst = '{0: a, default: dval};
      assign mat_dst = '{'{a, b}, '{8'hC0, dval}};
      assign mat_copy = mat_dst;

      initial begin
        slice_dst[0] = 8'hF0;
        slice_dst[3] = 8'hF3;
        src_arr[0] = 8'h11;
        src_arr[1] = 8'h22;
        src_arr[2] = 8'h33;
        src_arr[3] = 8'h44;
        a = 8'h01;
        b = 8'h02;
        dval = 8'h77;
        #1;
        $display("t1_dst=%h,%h,%h,%h", dst_arr[0], dst_arr[1], dst_arr[2], dst_arr[3]);
        $display("t1_wire=%h,%h,%h,%h", wire_dst[0], wire_dst[1], wire_dst[2], wire_dst[3]);
        $display("t1_slice=%h,%h,%h,%h", slice_dst[0], slice_dst[1], slice_dst[2], slice_dst[3]);
        $display("t1_pat=%h,%h,%h,%h", pat_dst[0], pat_dst[1], pat_dst[2], pat_dst[3]);
        $display("t1_def=%h,%h,%h,%h", def_dst[0], def_dst[1], def_dst[2], def_dst[3]);
        $display("t1_mat=%h,%h,%h,%h",
                 mat_copy[0][0], mat_copy[0][1], mat_copy[1][0], mat_copy[1][1]);

        src_arr[0] = 8'hA1;
        src_arr[1] = 8'hB2;
        src_arr[2] = 8'hC3;
        src_arr[3] = 8'hD4;
        a = 8'h19;
        b = 8'h28;
        dval = 8'h99;
        #1;
        $display("t2_dst=%h,%h,%h,%h", dst_arr[0], dst_arr[1], dst_arr[2], dst_arr[3]);
        $display("t2_wire=%h,%h,%h,%h", wire_dst[0], wire_dst[1], wire_dst[2], wire_dst[3]);
        $display("t2_slice=%h,%h,%h,%h", slice_dst[0], slice_dst[1], slice_dst[2], slice_dst[3]);
        $display("t2_pat=%h,%h,%h,%h", pat_dst[0], pat_dst[1], pat_dst[2], pat_dst[3]);
        $display("t2_def=%h,%h,%h,%h", def_dst[0], def_dst[1], def_dst[2], def_dst[3]);
        $display("t2_mat=%h,%h,%h,%h",
                 mat_copy[0][0], mat_copy[0][1], mat_copy[1][0], mat_copy[1][1]);
        $finish;
      end
    endmodule
  )sv";

  const auto res = CompileAndRun(kSrc);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text,
            "t1_dst=11,22,33,44\n"
            "t1_wire=11,22,33,44\n"
            "t1_slice=f0,11,22,f3\n"
            "t1_pat=01,02,aa,55\n"
            "t1_def=01,77,77,77\n"
            "t1_mat=01,02,c0,77\n"
            "t2_dst=a1,b2,c3,d4\n"
            "t2_wire=a1,b2,c3,d4\n"
            "t2_slice=f0,a1,b2,f3\n"
            "t2_pat=19,28,aa,55\n"
            "t2_def=19,99,99,99\n"
            "t2_mat=19,28,c0,99\n");
}

TEST(SvppTypesExprIeeeTest, ContinuousAssignConstAndRealUnpackedArrays) {
  static constexpr const char* kSrc = R"sv(
    module top;
      localparam logic [7:0] CONST_ARR [0:3] = '{8'h11, 8'h22, 8'h33, 8'h44};
      localparam real REAL_PARAM [0:1] = '{1.5, 2.5};

      logic [7:0] const_dst[0:3];
      real real_pat[0:1];
      real real_const[0:1];
      real real_copy[0:1];
      int k;

      assign const_dst = CONST_ARR;
      assign real_pat = '{1.5, k};
      assign real_const = REAL_PARAM;
      assign real_copy = real_pat;

      initial begin
        k = 7;
        #1;
        $display("const=%h,%h,%h,%h",
                 const_dst[0], const_dst[1], const_dst[2], const_dst[3]);
        $display("rparam=%.2f,%.2f eq=%0d",
                 real_const[0], real_const[1],
                 (real_const[0] == 1.5 && real_const[1] == 2.5));
        $display("rpat1=%.2f,%.2f copy1=%.2f,%.2f eq=%0d",
                 real_pat[0], real_pat[1], real_copy[0], real_copy[1],
                 (real_pat[0] == 1.5 && real_pat[1] == 7.0 &&
                  real_copy[0] == 1.5 && real_copy[1] == 7.0));
        k = -3;
        #1;
        $display("rpat2=%.2f,%.2f copy2=%.2f,%.2f eq=%0d",
                 real_pat[0], real_pat[1], real_copy[0], real_copy[1],
                 (real_pat[0] == 1.5 && real_pat[1] == -3.0 &&
                  real_copy[0] == 1.5 && real_copy[1] == -3.0));
        $finish;
      end
    endmodule
  )sv";

  const std::string expected =
      "const=11,22,33,44\n"
      "rparam=1.50,2.50 eq=1\n"
      "rpat1=1.50,7.00 copy1=1.50,7.00 eq=1\n"
      "rpat2=1.50,-3.00 copy2=1.50,-3.00 eq=1\n";

  const auto scalar = CompileAndRun(kSrc);
  ASSERT_TRUE(scalar.has_value()) << scalar.error().Format();
  EXPECT_EQ(scalar->stdout_text, expected);

  svpp::sim::RunOptions par_opts;
  par_opts.backend = svpp::sim::BackendKind::kCpuParallel;
  par_opts.threads = 2;
  const auto parallel = CompileAndRun(kSrc, std::move(par_opts));
  ASSERT_TRUE(parallel.has_value()) << parallel.error().Format();
  EXPECT_EQ(parallel->stdout_text, expected);

  // Unpacked array shape mismatch in continuous assignment must fail elaboration.
  const auto bad = svpp::frontend::CompileString(
      "cont_assign_shape_mismatch.sv",
      "module top;\n"
      "  logic [7:0] src[0:3];\n"
      "  logic [7:0] dst[0:2];\n"
      "  assign dst = src;\n"
      "endmodule\n");
  ASSERT_FALSE(bad.has_value());
  EXPECT_EQ(bad.error().code, svpp::ErrorCode::kElaboration);
}

TEST(SvppTypesExprIeeeTest, ContinuousAssignFuncReadingRealUnpackedArray) {
  static constexpr const char* kSrc = R"sv(
    module top;
      real real_pat[0:1];
      int k;
      logic lt;

      assign real_pat = '{1.5, k};

      function automatic logic is_second_less();
        return (real_pat[1] < real_pat[0]);
      endfunction

      assign lt = is_second_less();

      initial begin
        k = -3;
        #1;
        $display("neg_lt=%0d", lt);
        k = 4;
        #1;
        $display("pos_lt=%0d", lt);
        $finish;
      end
    endmodule
  )sv";

  const std::string expected =
      "neg_lt=1\n"
      "pos_lt=0\n";

  const auto scalar = CompileAndRun(kSrc);
  ASSERT_TRUE(scalar.has_value()) << scalar.error().Format();
  EXPECT_EQ(scalar->stdout_text, expected);

  svpp::sim::RunOptions par_opts;
  par_opts.backend = svpp::sim::BackendKind::kCpuParallel;
  par_opts.threads = 2;
  const auto parallel = CompileAndRun(kSrc, std::move(par_opts));
  ASSERT_TRUE(parallel.has_value()) << parallel.error().Format();
  EXPECT_EQ(parallel->stdout_text, expected);
}

TEST(SvppTypesExprIeeeTest, UnsizedFillLiteralsContextAndDynamicOperands) {
  static constexpr const char* kSrc = R"sv(
    class WidthProvider;
      logic [63:0] wide_v;
      logic [7:0] narrow_v;
      function new(logic [63:0] w, logic [7:0] n);
        wide_v = w;
        narrow_v = n;
      endfunction
      virtual function logic [63:0] get_wide();
        return wide_v;
      endfunction
      virtual function logic [7:0] get_narrow();
        return narrow_v;
      endfunction
    endclass

    module top;
      logic [127:0] w_ones, w_zeros, w_xs, w_zs;
      logic [63:0] x_sel_t, x_sel_f, x_merge_eq, x_merge_diff;
      logic [7:0] a;
      logic [15:0] t16_t, t16_f, add16, cat16;
      logic sel_t, sel_f, sel_x;

      initial begin
        WidthProvider wp;
        wp = new(64'hFFFF_FFFF_FFFF_FFFF, 8'hFF);
        sel_t = 1'b1;
        sel_f = 1'b0;
        sel_x = 1'bx;
        a = 8'h05;

        w_ones  = '1;
        w_zeros = '0;
        w_xs    = 'x;
        w_zs    = 'z;
        $display("WIDE=%0d,%0d,%0d,%0d",
                 w_ones === {128{1'b1}},
                 w_zeros === {128{1'b0}},
                 w_xs === {128{1'bx}},
                 w_zs === {128{1'bz}});

        x_sel_t = sel_t ? 'x : 'z;
        x_sel_f = sel_f ? 'x : 'z;
        x_merge_eq = sel_x ? '1 : '1;
        x_merge_diff = sel_x ? '1 : '0;
        $display("TERN64=%0d,%0d,%0d,%0d",
                 x_sel_t === {64{1'bx}},
                 x_sel_f === {64{1'bz}},
                 x_merge_eq === {64{1'b1}},
                 x_merge_diff === {64{1'bx}});

        t16_t = sel_t ? '1 : a;
        t16_f = sel_f ? '1 : a;
        add16 = a + '1;
        cat16 = {4'hA, '1};
        $display("BIN=%04h,%04h,%04h,%04h eq=%0d,%0d",
                 t16_t, t16_f, add16, cat16,
                 (8'hFF == '1), (a == '1));

        $display("DYN=%0d,%0d,%0d,%016h,%016h",
                 (wp.get_wide() == '1),
                 ('1 == wp.get_wide()),
                 (wp.get_narrow() == '1),
                 (wp.get_wide() + '1),
                 (sel_t ? '1 : wp.get_wide()));
        $finish;
      end
    endmodule
  )sv";

  const auto res = CompileAndRun(kSrc);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text,
            "WIDE=1,1,1,1\n"
            "TERN64=1,1,1,1\n"
            "BIN=ffff,0005,0004,0015 eq=1,0\n"
            "DYN=1,1,1,fffffffffffffffe,ffffffffffffffff\n");
}

TEST(SvppTypesExprIeeeTest, AssignHvlContainerToFixedArrayWholeAndSubArray) {
  static constexpr const char* kSrc = R"sv(
    typedef struct packed {
      logic [7:0] hi;
      logic [7:0] lo;
    } pair_t;

    module top;
      logic [7:0] fix1d[0:3];
      bit [7:0] fix2s[0:2];
      int fix2d[0:1][0:2];
      pair_t fix_st[0:1];
      real fix_r[0:1];
      int notify_cnt = 0;

      always @(fix1d[2]) begin
        notify_cnt++;
      end

      initial begin
        logic [7:0] dyn4[];
        logic [7:0] q4[$];
        int dyn_row[];
        int q_row[$];
        int dyn2d[][];
        pair_t st_q[$];
        real r_q[$];
        int idx;

        #1;
        // 1. Blocking whole-array copy from dyn array and queue + change notification.
        dyn4 = new[4];
        dyn4[0] = 8'h11; dyn4[1] = 8'h22; dyn4[2] = 8'h33; dyn4[3] = 8'h44;
        fix1d = dyn4;
        #1;
        $display("BLK_DYN=%02h,%02h,%02h,%02h n=%0d",
                 fix1d[0], fix1d[1], fix1d[2], fix1d[3], notify_cnt);

        // 2. 4-state container -> 2-state fixed array coercion (X/Z -> 0).
        q4 = '{8'hAA, 8'hXX, 8'h5Z};
        fix2s = q4;
        $display("COERCE2S=%02h,%02h,%02h", fix2s[0], fix2s[1], fix2s[2]);

        // 3. Multi-D whole-array and sub-array copies (blocking & NBA).
        dyn2d = new[2];
        dyn2d[0] = new[3]; dyn2d[1] = new[3];
        dyn2d[0][0] = 1; dyn2d[0][1] = 2; dyn2d[0][2] = 3;
        dyn2d[1][0] = 4; dyn2d[1][1] = 5; dyn2d[1][2] = 6;
        fix2d = dyn2d;
        dyn_row = new[3];
        dyn_row[0] = 70; dyn_row[1] = 80; dyn_row[2] = 90;
        fix2d[1] = dyn_row;
        $display("SUB_BLK=%0d,%0d,%0d;%0d,%0d,%0d",
                 fix2d[0][0], fix2d[0][1], fix2d[0][2],
                 fix2d[1][0], fix2d[1][1], fix2d[1][2]);

        q_row = '{100, 200, 300};
        fix2d[0] <= q_row;
        q_row[0] = 999;
        #1;
        $display("SUB_NBA=%0d,%0d,%0d", fix2d[0][0], fix2d[0][1], fix2d[0][2]);

        // 4. Blocking intra-assignment delay (`= #3`) snapshots index & container.
        q_row = '{7, 8, 9};
        idx = 1;
        fork
          begin
            fix2d[idx] = #3 q_row;
          end
          begin
            #1;
            idx = 0;
            q_row[0] = 555;
          end
        join
        $display("INTRA=%0d,%0d,%0d;%0d,%0d,%0d",
                 fix2d[0][0], fix2d[0][1], fix2d[0][2],
                 fix2d[1][0], fix2d[1][1], fix2d[1][2]);

        // 5. Struct and real container -> fixed array.
        st_q.push_back('{hi: 8'hAB, lo: 8'hCD});
        st_q.push_back('{hi: 8'h12, lo: 8'h34});
        fix_st = st_q;
        r_q.push_back(1.25);
        r_q.push_back(2.50);
        fix_r = r_q;
        $display("ST_REAL=%02h%02h,%02h%02h,%.2f,%.2f",
                 fix_st[0].hi, fix_st[0].lo, fix_st[1].hi, fix_st[1].lo,
                 fix_r[0], fix_r[1]);

        // 6. NBA with intra-assignment delay (`<= #2`) triggers change notification.
        q4 = '{8'hA0, 8'hB0, 8'hC0, 8'hD0};
        fix1d <= #2 q4;
        q4[2] = 8'h00;
        #3;
        $display("NBA_DEL=%02h,%02h,%02h,%02h n=%0d",
                 fix1d[0], fix1d[1], fix1d[2], fix1d[3], notify_cnt);
        $finish;
      end
    endmodule
  )sv";

  const auto res = CompileAndRun(kSrc);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text,
            "BLK_DYN=11,22,33,44 n=1\n"
            "COERCE2S=aa,00,50\n"
            "SUB_BLK=1,2,3;70,80,90\n"
            "SUB_NBA=100,200,300\n"
            "INTRA=100,200,300;7,8,9\n"
            "ST_REAL=abcd,1234,1.25,2.50\n"
            "NBA_DEL=a0,b0,c0,d0 n=2\n");
}

TEST(SvppTypesExprIeeeTest, ChainedObjectVirtualInterfaceTypeInference) {
  static constexpr const char* kSrc = R"sv(
    interface sub_if;
      logic [63:0] deep_u64;
    endinterface

    interface lane_if;
      logic [7:0] u8;
      logic signed [7:0] s8;
      logic [63:0] u64;
      real rval;
      sub_if sub();
    endinterface

    class LeafHolder;
      virtual lane_if vif;
    endclass

    class OuterHolder;
      LeafHolder leaf;
    endclass

    module top;
      lane_if u0();
      lane_if u1();
      virtual lane_if vif_arr[2];

      initial begin
        OuterHolder outer;
        logic sel;
        outer = new();
        sel = 1'b1;
        outer.leaf = new();
        outer.leaf.vif = u0;
        vif_arr[0] = u0;
        vif_arr[1] = u1;

        u0.u8 = 8'hFF;
        u0.s8 = -8'sd5;
        u0.u64 = 64'hFFFF_FFFF_FFFF_FFFF;
        u0.rval = 2.25;
        u0.sub.deep_u64 = 64'hFFFF_FFFF_FFFF_FFFF;
        u1.u64 = 64'hFFFF_FFFF_FFFF_FFFF;

        $display("CHAIN=%0d,%0d,%0d,%0d,%0d",
                 (outer.leaf.vif.u8 == '1),
                 (outer.leaf.vif.u64 == '1),
                 (outer.leaf.vif.s8 < 0),
                 (outer.leaf.vif.sub.deep_u64 == '1),
                 (vif_arr[1].u64 == '1));
        $display("TERN_REAL=%016h,%02h,%.2f",
                 (sel ? '1 : outer.leaf.vif.u64),
                 (sel ? '1 : outer.leaf.vif.u8),
                 (outer.leaf.vif.rval + 0.5));
        $finish;
      end
    endmodule
  )sv";

  const auto res = CompileAndRun(kSrc);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text,
            "CHAIN=1,1,1,1,1\n"
            "TERN_REAL=ffffffffffffffff,ff,2.75\n");
}

TEST(SvppTypesExprIeeeTest, HierarchicalAndInterfaceFixedArrayIndexing) {
  static constexpr const char* kSrc = R"sv(
    interface mem_if;
      int vec_desc[3:0];
      int vec_nz[5:2];
      logic [7:0] mat[0:1][3:1];
      int q[$];
    endinterface

    module sub_blk;
      int arr[3:0];
      int grid[0:1][2:0];
    endmodule

    class Agent;
      virtual mem_if vif;
    endclass

    module top;
      mem_if u_if();
      mem_if ifs[2]();
      sub_blk u_sub();

      initial begin
        Agent ag;
        logic [7:0] row_q[$];
        logic [7:0] row_out[3:1];
        int i;
        ag = new();
        ag.vif = u_if;

        // Hierarchical module fixed arrays with descending bounds.
        u_sub.arr[3] = 30; u_sub.arr[2] = 20; u_sub.arr[1] = 10; u_sub.arr[0] = 5;
        u_sub.grid[0][2] = 102; u_sub.grid[1][0] = 200;
        $display("SUB=%0d,%0d,%0d,%0d",
                 u_sub.arr[3], u_sub.arr[0], u_sub.grid[0][2], u_sub.grid[1][0]);

        // Interface & chained object-vif fixed arrays: descending, non-zero, 2D, and queue.
        ag.vif.vec_desc[3] = 300;
        ag.vif.vec_desc[0] = 100;
        ag.vif.vec_nz[5] = 55;
        ag.vif.vec_nz[2] = 22;
        ag.vif.mat[0][3] = 8'hA3;
        ag.vif.mat[0][2] = 8'hA2;
        ag.vif.mat[0][1] = 8'hA1;
        ag.vif.q.push_back(77);
        ag.vif.q.push_back(88);

        // Dynamic interface-array fixed-array element access.
        i = 1;
        ifs[i].vec_desc[2] = 444;
        ifs[i].mat[1][3] = 8'hD3;

        // Partial-dim sub-array write and read on virtual interface 2D array.
        row_q = '{8'hB3, 8'hB2, 8'hB1};
        ag.vif.mat[1] = row_q;
        row_out = ag.vif.mat[1];

        // Blocking intra-assignment delay write to vif fixed array element.
        i = 2;
        ag.vif.vec_nz[i] = #2 99;

        // NBA write to vif fixed array element.
        ag.vif.vec_desc[0] <= 111;
        #1;
        i = 1;
        $display("VIF=%0d,%0d,%0d,%0d MAT=%02h,%02h,%02h ROW=%02h,%02h,%02h Q=%0d,%0d IFARR=%0d,%02h",
                 ag.vif.vec_desc[3], ag.vif.vec_desc[0],
                 ag.vif.vec_nz[5], ag.vif.vec_nz[2],
                 ag.vif.mat[0][3], ag.vif.mat[1][2], u_if.mat[1][1],
                 row_out[3], row_out[2], row_out[1],
                 u_if.q[0], u_if.q[1],
                 ifs[i].vec_desc[2], ifs[i].mat[1][3]);
        $finish;
      end
    endmodule
  )sv";

  const auto res = CompileAndRun(kSrc);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text,
            "SUB=30,5,102,200\n"
            "VIF=300,111,55,99 MAT=a3,b2,b1 ROW=b3,b2,b1 Q=77,88 IFARR=444,d3\n");
}

TEST(SvppTypesExprIeeeTest, MultiDimRefFixedArrayWriteAndCopyOut) {
  static constexpr const char* kSrc = R"sv(
    module top;
      int mat[0:1][0:2];

      task automatic set_elem(output int dst, input int val);
        dst = val;
      endtask

      task automatic add_elem(inout int dst, input int delta);
        dst = dst + delta;
      endtask

      task automatic mutate_mat(ref int m[0:1][0:2], input int r, input int c, input int v);
        m[r][c] = v;
        set_elem(m[1][2], 99);
        add_elem(m[r][c], 5);
      endtask

      initial begin
        mat[0][0] = 1; mat[0][1] = 2; mat[0][2] = 3;
        mat[1][0] = 4; mat[1][1] = 5; mat[1][2] = 6;
        mutate_mat(mat, 0, 1, 42);
        $display("MAT=%0d,%0d,%0d;%0d,%0d,%0d",
                 mat[0][0], mat[0][1], mat[0][2],
                 mat[1][0], mat[1][1], mat[1][2]);
        $finish;
      end
    endmodule
  )sv";

  const auto res = CompileAndRun(kSrc);
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text, "MAT=1,47,3;4,5,99\n");
}

}  // namespace
