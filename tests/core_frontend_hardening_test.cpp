/**
 * @file core_frontend_hardening_test.cpp
 * @brief Wave 2A regression tests for `svpp_base`, `svpp_ir`, and `svpp_frontend` hardening fixes.
 */
#include <gtest/gtest.h>

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <limits>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "svpp/base/diagnostic.hpp"
#include "svpp/base/state_buffer.hpp"
#include "svpp/base/text_util.hpp"
#include "svpp/base/ui.hpp"
#include "svpp/frontend/ip_protect.hpp"
#include "svpp/frontend/lower.hpp"
#include "svpp/frontend/separate_compile.hpp"
#include "svpp/ir/design.hpp"
#include "svpp/ir/gls_timing.hpp"
#include "svpp/ir/partition.hpp"
#include "svpp/sim/kernel.hpp"

namespace {

using namespace svpp;

std::string RunAndCaptureStdout(std::string_view sv_source) {
  auto compiled = frontend::CompileStringWithDiagnostics("hardening.sv", std::string(sv_source));
  EXPECT_FALSE(compiled.diagnostics.HasErrors())
      << (compiled.diagnostics.Empty() ? "" : compiled.diagnostics.Diagnostics().front().message);
  if (compiled.diagnostics.HasErrors() || !compiled.design.has_value()) {
    return {};
  }
  sim::Kernel kernel(*compiled.design);
  auto res = kernel.Run();
  EXPECT_TRUE(res.has_value()) << (res.has_value() ? "" : res.error().message);
  return res.has_value() ? res->stdout_text : std::string{};
}

struct ScopedTempDir {
  std::filesystem::path path;
  explicit ScopedTempDir(std::string_view tag) {
    static std::atomic<uint64_t> counter{0};
    path = std::filesystem::temp_directory_path() /
           ("svpp_wave2a_" + std::string(tag) + "_" + std::to_string(counter.fetch_add(1)));
    std::error_code ec;
    std::filesystem::remove_all(path, ec);
    std::filesystem::create_directories(path, ec);
  }
  ~ScopedTempDir() {
    std::error_code ec;
    std::filesystem::remove_all(path, ec);
  }
};

// =============================================================================
// 1. svpp_base::text_util & diagnostic defaults
// =============================================================================

TEST(CoreFrontendHardeningTest, TextUtilHelpers) {
  EXPECT_EQ(base::ToLowerAscii("AbC_123-XyZ"), "abc_123-xyz");
  EXPECT_EQ(base::ToUpperAscii("AbC_123-XyZ"), "ABC_123-XYZ");
  EXPECT_EQ(base::TrimAscii(" \t\r\n  hello world \n\t "), "hello world");
  EXPECT_EQ(base::TrimAscii("   \t\n  "), "");

  std::string raw_json = "a\"b\\c\nd\re\tf\bg\fh";
  raw_json.push_back(static_cast<char>(0x07));
  raw_json.push_back(static_cast<char>(0x1B));
  EXPECT_EQ(base::EscapeJson(raw_json), "a\\\"b\\\\c\\nd\\re\\tf\\bg\\fh\\u0007\\u001b");

  EXPECT_EQ(base::EscapeXml("<tag a=\"1\" b='2'>&</tag>"),
            "&lt;tag a=&quot;1&quot; b=&apos;2&apos;&gt;&amp;&lt;/tag&gt;");

  EXPECT_EQ(base::Fnv1a64(std::string_view{}), base::kFnv1a64OffsetBasis);
  const std::string sample = "svpp-wave2a-hash";
  const std::span<const uint8_t> bytes(reinterpret_cast<const uint8_t*>(sample.data()),
                                       sample.size());
  EXPECT_EQ(base::Fnv1a64(sample), base::Fnv1a64(bytes));
  const uint64_t h1 = base::Fnv1a64(std::string_view("svpp-"));
  const uint64_t h2 = base::Fnv1a64(std::string_view("wave2a-hash"), h1);
  EXPECT_EQ(h2, base::Fnv1a64(sample));
}

TEST(CoreFrontendHardeningTest, DiagnosticDefaultsUpdated) {
  DiagnosticBag bag;
  EXPECT_FALSE(bag.HasErrors());
  const std::string sarif = svpp::RenderSarif(bag);
  EXPECT_NE(sarif.find("mayurkubavat/svpp"), std::string::npos);
  EXPECT_NE(sarif.find("1.13.1"), std::string::npos);
}

// =============================================================================
// 2. svpp_base::WriteAtomicFile & StateBuffer hardening
// =============================================================================

TEST(CoreFrontendHardeningTest, WriteAtomicFileConcurrentAndErrorPath) {
  ScopedTempDir tmp("atomic");
  const auto target = tmp.path / "state.json";

  std::vector<std::thread> workers;
  for (int t = 0; t < 4; ++t) {
    workers.emplace_back([&, t]() {
      for (int i = 0; i < 10; ++i) {
        const std::string payload =
            "{\"t\":" + std::to_string(t) + ",\"i\":" + std::to_string(i) + "}";
        auto st = WriteAtomicFile(target, payload);
        EXPECT_TRUE(st.has_value());
      }
    });
  }
  for (auto& th : workers) {
    th.join();
  }
  ASSERT_TRUE(std::filesystem::exists(target));

  // Attempting to write through a regular file as a parent directory must fail with kIo.
  const auto blocker = tmp.path / "not_a_dir";
  {
    std::ofstream f(blocker);
    f << "x";
  }
  auto bad_st = WriteAtomicFile(blocker / "child.txt", "hello");
  ASSERT_FALSE(bad_st.has_value());
  EXPECT_EQ(bad_st.error().code, ErrorCode::kIo);
}

TEST(CoreFrontendHardeningTest, StateBufferCertificateCoversArraysAndOverflowGuard) {
  StateBuffer small_buf;
  (void)small_buf.AddSignal(32, false, true, Logic4::Zero(32));
  (void)small_buf.AddArray(32, 2, false, true, Logic4::Zero(32));

  StateBuffer big_buf;
  (void)big_buf.AddSignal(32, false, true, Logic4::Zero(32));
  (void)big_buf.AddArray(32, 16, false, true, Logic4::Zero(32));

  const auto big_cert = big_buf.BuildLayoutCertificate();
  ASSERT_TRUE(big_cert.has_value());
  EXPECT_TRUE(big_cert->Covers(big_buf));
  EXPECT_FALSE(big_cert->Covers(small_buf));

  // Guard 32-bit array word-offset overflow cleanly instead of wrapping.
  StateBuffer overflow_buf;
  const ArrayId bad_aid = overflow_buf.AddArray(1024u, 0x40000000u, false, true, Logic4::Zero(32));
  EXPECT_FALSE(bad_aid.IsValid());
}

// =============================================================================
// 3. svpp_ir hardening: IEEE 1735 fail-closed, Table 30-2, SDF/Tfile, ExprTypes, Partition
// =============================================================================

TEST(CoreFrontendHardeningTest, Ip1735VisibilityHelpersFailClosed) {
  ir::SimDesign design;

  ir::SimSignal prot_oob;
  prot_oob.id = SignalId(0);
  prot_oob.scope = ScopeId(99);
  prot_oob.ip_protected = true;
  design.signals.push_back(prot_oob);

  ir::SimSignal prot_inv;
  prot_inv.id = SignalId(1);
  prot_inv.scope = ScopeId::Invalid();
  prot_inv.ip_protected = true;
  design.signals.push_back(prot_inv);

  ir::SimSignal unprot;
  unprot.id = SignalId(2);
  unprot.scope = ScopeId::Invalid();
  unprot.ip_protected = false;
  design.signals.push_back(unprot);

  ir::SimArray prot_arr;
  prot_arr.id = ArrayId(0);
  prot_arr.scope = ScopeId(99);
  prot_arr.ip_protected = true;
  design.arrays.push_back(prot_arr);

  EXPECT_FALSE(design.IsSignalWaveformAllowed(SignalId(0)));
  EXPECT_FALSE(design.IsSignalVpiAllowed(SignalId(0)));
  EXPECT_FALSE(design.IsSignalDebugAllowed(SignalId(0)));
  EXPECT_FALSE(design.IsSignalWaveformAllowed(SignalId(1)));
  EXPECT_FALSE(design.IsSignalVpiAllowed(SignalId(1)));
  EXPECT_FALSE(design.IsSignalDebugAllowed(SignalId(1)));
  EXPECT_FALSE(design.IsArrayWaveformAllowed(ArrayId(0)));
  EXPECT_FALSE(design.IsArrayVpiAllowed(ArrayId(0)));

  EXPECT_TRUE(design.IsSignalWaveformAllowed(SignalId(2)));
  EXPECT_TRUE(design.IsSignalVpiAllowed(SignalId(2)));
  EXPECT_TRUE(design.IsSignalDebugAllowed(SignalId(2)));
}

TEST(CoreFrontendHardeningTest, DelayTupleTable30_2SixTupleXTransitions) {
  ir::DelayTuple dt;
  // [0]=0->1, [1]=1->0, [2]=0->Z, [3]=Z->1, [4]=1->Z, [5]=Z->0
  dt.values = {
      ir::DelayTriplet::Single(10.0),  // t01
      ir::DelayTriplet::Single(20.0),  // t10
      ir::DelayTriplet::Single(4.0),   // t0z
      ir::DelayTriplet::Single(6.0),   // tz1
      ir::DelayTriplet::Single(12.0),  // t1z
      ir::DelayTriplet::Single(8.0),   // tz0
  };

  using enum Bit4;
  constexpr auto kTyp = ir::MtmCorner::kTyp;
  EXPECT_DOUBLE_EQ(dt.SelectTransition(kZero, kX, kTyp), 4.0);  // min(t01=10, t0z=4)
  EXPECT_DOUBLE_EQ(dt.SelectTransition(kX, kOne, kTyp), 6.0);   // min(t01=10, tz1=6)
  EXPECT_DOUBLE_EQ(dt.SelectTransition(kOne, kX, kTyp), 12.0);  // min(t10=20, t1z=12)
  EXPECT_DOUBLE_EQ(dt.SelectTransition(kX, kZero, kTyp), 8.0);  // min(t10=20, tz0=8)
  EXPECT_DOUBLE_EQ(dt.SelectTransition(kX, kZ, kTyp), 4.0);     // min(t0z=4, t1z=12)
  EXPECT_DOUBLE_EQ(dt.SelectTransition(kZ, kX, kTyp), 6.0);     // min(tz1=6, tz0=8)
}

TEST(CoreFrontendHardeningTest, SdfParserParenthesizedCondAndEdgeKeywords) {
  const std::string sdf = R"(
(DELAYFILE
  (SDFVERSION "3.0")
  (TIMESCALE 1ns)
  (CELL
    (CELLTYPE "dff_cell")
    (INSTANCE u_dff)
    (DELAY
      (ABSOLUTE
        (COND ((EN == 1'b1) && (RST == 1'b0))
          (IOPATH (01 CLK) Q (1.5:2.0:2.5) (1.0:1.5:2.0)))
      )
    )
  )
)
)";
  auto parsed = ir::ParseSdfString(sdf);
  ASSERT_TRUE(parsed.has_value()) << parsed.error().message;
  ASSERT_EQ(parsed->cells.size(), 1u);
  ASSERT_EQ(parsed->cells[0].delays.size(), 1u);
  const auto& iop = parsed->cells[0].delays[0];
  EXPECT_EQ(iop.src.port, "CLK");
  EXPECT_EQ(iop.dst.port, "Q");
  EXPECT_EQ(iop.src.edge, ir::GlsEdgeKind::kEdge01);
  EXPECT_NE(iop.src.cond_text.find("EN"), std::string::npos);
  EXPECT_NE(iop.src.cond_text.find("RST"), std::string::npos);
  ASSERT_FALSE(iop.delays.values.empty());
  EXPECT_DOUBLE_EQ(iop.delays.values[0].Select(ir::MtmCorner::kTyp), 2.0);
}

TEST(CoreFrontendHardeningTest, TfileUnterminatedBlockCommentReturnsError) {
  auto res = ir::ParseTfileString("PATH top.u0 /* unterminated comment");
  EXPECT_FALSE(res.has_value());
}

TEST(CoreFrontendHardeningTest, ExprTypesLocalReadAndOverflowGuards) {
  ir::SimDesign design;
  ir::SimProcess proc;
  proc.id = ProcessId(0);
  proc.locals.push_back(ir::LocalSlotMeta{
      .name = "x",
      .width = 12,
      .is_signed = true,
      .four_state = false,
  });

  // Build `x + {2000000000{4'b1010}}` to exercise LocalReadExpr caching from `proc.locals`
  // and ReplicateIrExpr uint32_t overflow clamping.
  auto local_read = std::make_unique<ir::IrExpr>(ir::IrExpr{
      .node = ir::LocalReadExpr{.slot = 0, .width = 1, .is_signed = false, .four_state = true},
  });

  ir::ReplicateIrExpr rep;
  rep.count = 2000000000u;
  rep.parts.push_back(std::make_unique<ir::IrExpr>(ir::IrExpr{
      .node = ir::ConstExpr{.value = Logic4::Zero(4, false)},
  }));
  auto rep_expr = std::make_unique<ir::IrExpr>(ir::IrExpr{.node = std::move(rep)});

  auto sum_expr = std::make_unique<ir::IrExpr>(ir::IrExpr{
      .node =
          ir::BinaryIrExpr{
              .op = ir::IrBinaryOp::kAdd, .lhs = std::move(local_read), .rhs = std::move(rep_expr)},
  });

  // Also check AssignmentIrExpr with null lhs/rhs doesn't crash and valid rhs caches cleanly.
  auto assign_expr = std::make_unique<ir::IrExpr>(ir::IrExpr{
      .node =
          ir::AssignmentIrExpr{
              .lhs = std::make_unique<ir::IrLvalue>(
                  ir::IrLvalue{.target = ir::LocalLval{.slot = 0, .width = 12, .is_signed = true}}),
              .rhs = std::move(sum_expr),
          },
  });

  ir::AssignIrStmt stmt;
  stmt.lhs = ir::IrLvalue{.target = ir::LocalLval{.slot = 0, .width = 12, .is_signed = true}};
  stmt.rhs = std::move(assign_expr);
  proc.body = std::make_unique<ir::IrStmt>(ir::IrStmt{.node = std::move(stmt)});
  design.processes.push_back(std::move(proc));

  ir::PrecomputeExprTypes(design);

  const auto& as = std::get<ir::AssignIrStmt>(design.processes[0].body->node);
  const auto& ae = std::get<ir::AssignmentIrExpr>(as.rhs->node);
  const auto& bin = std::get<ir::BinaryIrExpr>(ae.rhs->node);
  EXPECT_EQ(bin.lhs->cached_width, 12u);
  EXPECT_TRUE(bin.lhs->cached_signed);
  // Overflowing replication width falls back safely to 0 (uncached) instead of wrapping uint32_t.
  EXPECT_EQ(bin.rhs->cached_width, 0u);
}

TEST(CoreFrontendHardeningTest, PartitionPlanGuardsWawAndNonNumericArrays) {
  ir::SimDesign design;
  design.scopes.push_back(ir::SimScope{.id = ScopeId(0), .name = "top", .full_path = "top"});

  design.signals.push_back(ir::SimSignal{
      .id = SignalId(0), .scope = ScopeId(0), .name = "bus", .full_path = "top.bus", .width = 8});
  design.signals.push_back(ir::SimSignal{
      .id = SignalId(1), .scope = ScopeId(0), .name = "in", .full_path = "top.in", .width = 1});

  // Comb block with disjoint bit-slice writes to SignalId(0) — must NOT be split across tasks!
  ir::BlockIrStmt blk;
  for (uint32_t bit = 0; bit < 2; ++bit) {
    ir::AssignIrStmt st;
    st.lhs = ir::IrLvalue{
        .target = ir::SignalLval{
            .signal = SignalId(0),
            .slice = ir::BitSliceTarget{.const_lsb = bit, .width = 1, .raw_zero_based = true},
        }};
    st.rhs =
        std::make_unique<ir::IrExpr>(ir::IrExpr{.node = ir::SignalReadExpr{.signal = SignalId(1)}});
    blk.stmts.push_back(std::make_unique<ir::IrStmt>(ir::IrStmt{.node = std::move(st)}));
  }
  ir::SimProcess p;
  p.id = ProcessId(0);
  p.scope = ScopeId(0);
  p.kind = ir::SimProcessKind::kAlwaysComb;
  p.sensitivity.push_back(ir::Sensitivity{.signal = SignalId(1), .edge = ir::IrEdge::kLevel});
  p.body = std::make_unique<ir::IrStmt>(ir::IrStmt{.node = std::move(blk)});
  design.processes.push_back(std::move(p));

  const auto plan = ir::BuildPartitionPlan(design, 4);
  ASSERT_EQ(plan.parallel_block_split.size(), 1u);
  EXPECT_FALSE(plan.parallel_block_split[0]);

  // Non-numeric array (string elements) should disqualify parallel-safe classification.
  ir::SimDesign design2;
  design2.scopes.push_back(ir::SimScope{.id = ScopeId(0), .name = "top", .full_path = "top"});
  design2.signals.push_back(ir::SimSignal{
      .id = SignalId(0), .scope = ScopeId(0), .name = "out", .full_path = "top.out", .width = 32});
  design2.arrays.push_back(ir::SimArray{.id = ArrayId(0),
                                        .scope = ScopeId(0),
                                        .name = "strs",
                                        .full_path = "top.strs",
                                        .elem_width = 64,
                                        .hvl_elem_kind = ir::HvlKind::kString});
  ir::SimProcess p2;
  p2.id = ProcessId(0);
  p2.scope = ScopeId(0);
  p2.kind = ir::SimProcessKind::kContinuousAssign;
  ir::ArrayReadExpr aread;
  aread.array = ArrayId(0);
  aread.indices.push_back(
      std::make_unique<ir::IrExpr>(ir::IrExpr{.node = ir::ConstExpr{.value = Logic4::Zero(32)}}));
  ir::AssignIrStmt st2;
  st2.lhs = ir::IrLvalue{.target = ir::SignalLval{.signal = SignalId(0)}};
  st2.rhs = std::make_unique<ir::IrExpr>(ir::IrExpr{.node = std::move(aread)});
  p2.body = std::make_unique<ir::IrStmt>(ir::IrStmt{.node = std::move(st2)});
  design2.processes.push_back(std::move(p2));

  const auto plan2 = ir::BuildPartitionPlan(design2, 4);
  ASSERT_EQ(plan2.parallel_eligible.size(), 1u);
  EXPECT_FALSE(plan2.parallel_eligible[0]);
}

// =============================================================================
// 4. svpp_frontend hardening fixes
// =============================================================================

TEST(CoreFrontendHardeningTest, LocalPackedBoundsBitAndSliceSelect) {
  const std::string out = RunAndCaptureStdout(R"(
module top;
  initial begin
    automatic logic [1:4] asc = 4'b1010;
    automatic logic [7:4] off = 4'b1100;
    $display("asc=%b%b off=%b%b slice=%b", asc[1], asc[4], off[7], off[4], off[7:6]);
  end
endmodule
)");
  EXPECT_EQ(out, "asc=10 off=10 slice=11\n");
}

TEST(CoreFrontendHardeningTest, RejectsNonConstPackedRangeSliceAllowsQueueSlice) {
  auto bad = frontend::CompileStringWithDiagnostics("bad_slice.sv", R"(
module top;
  logic [7:0] v;
  int i, j;
  logic [3:0] y;
  always_comb y = v[i:j];
endmodule
)");
  EXPECT_TRUE(bad.diagnostics.HasErrors());

  const std::string out = RunAndCaptureStdout(R"(
module top;
  int q[$];
  int sub[$];
  int lo, hi;
  initial begin
    q = '{10, 20, 30, 40};
    lo = 1;
    hi = 2;
    sub = q[lo:hi];
    $display("sz=%0d v0=%0d v1=%0d", sub.size(), sub[0], sub[1]);
  end
endmodule
)");
  EXPECT_EQ(out, "sz=2 v0=20 v1=30\n");
}

TEST(CoreFrontendHardeningTest, DynamicIndexedPartSelectWidthInference) {
  const std::string out = RunAndCaptureStdout(R"(
module top;
  logic [15:0] bus = 16'hABCD;
  int idx = 4;
  logic [7:0] packed_out;
  initial begin
    packed_out = {bus[idx +: 4], 4'h5};
    $display("out=%h", packed_out);
  end
endmodule
)");
  EXPECT_EQ(out, "out=c5\n");
}

TEST(CoreFrontendHardeningTest, StaticLogic64BitAndGenConstArithmeticShift) {
  const std::string out = RunAndCaptureStdout(R"(
module top;
  localparam longint BIG = (64'sd1 << 40) + 64'sd7;
  localparam int SHIFTED = ((-8) >>> 2);
  generate
    if (((-8) >>> 2) == -2) begin : g_ok
      initial $display("gen=ok big=%0d sh=%0d", BIG, SHIFTED);
    end else begin : g_bad
      initial $display("gen=bad");
    end
  endgenerate
endmodule
)");
  EXPECT_EQ(out, "gen=ok big=1099511627783 sh=-2\n");
}

TEST(CoreFrontendHardeningTest, NegativeReplicationAndConstRefIncDecRejected) {
  auto neg_rep = frontend::CompileStringWithDiagnostics("neg_rep.sv", R"(
module top;
  logic [7:0] x;
  initial x = {-2{4'b1010}};
endmodule
)");
  EXPECT_TRUE(neg_rep.diagnostics.HasErrors());

  auto const_ref_inc = frontend::CompileStringWithDiagnostics("const_ref_inc.sv", R"(
module top;
  task automatic bump(const ref int x);
    x++;
  endtask
  int a = 0;
  initial bump(a);
endmodule
)");
  EXPECT_TRUE(const_ref_inc.diagnostics.HasErrors());
}

TEST(CoreFrontendHardeningTest, SeparateCompileSnapshotTimescaleAndTopoPkgOrder) {
  ScopedTempDir tmp("sep");

  // 1. Analyze & elaborate two packages where pkg_a imports pkg_z (reverse alphabetical order),
  //    plus save & load snapshot with custom timescale_override.
  const auto pkg_a_file = tmp.path / "pkg_a.sv";
  const auto pkg_z_file = tmp.path / "pkg_z.sv";
  const auto top_file = tmp.path / "top.sv";
  {
    std::ofstream f(pkg_a_file);
    f << "package pkg_a; import pkg_z::*; localparam int VAL = BASE + 1; endpackage\n";
  }
  {
    std::ofstream f(pkg_z_file);
    f << "package pkg_z; localparam int BASE = 41; endpackage\n";
  }
  {
    std::ofstream f(top_file);
    f << "module top; import pkg_a::*; initial $display(\"val=%0d\", VAL); endmodule\n";
  }

  frontend::AnalyzeOptions aopts;
  aopts.lib_root_dir = tmp.path / "libs";
  aopts.work_library = "work";
  auto ares = frontend::AnalyzeToLibrary({pkg_a_file, pkg_z_file, top_file}, aopts);
  ASSERT_TRUE(ares.has_value()) << ares.error().message;
  ASSERT_TRUE(ares->Ok());

  frontend::ElaborateSnapshotOptions eopts;
  eopts.lib_root_dir = tmp.path / "libs";
  eopts.top_module = "top";
  eopts.library_search_order = {"work"};
  eopts.compile_opts.timescale_override = ir::TimescaleInfo{.unit_exp = -12, .precision_exp = -15};
  const auto snap_path = tmp.path / "snap.svppsnap";
  eopts.snapshot_out = snap_path;
  auto eres = frontend::ElaborateFromLibraries(eopts);
  ASSERT_TRUE(eres.has_value()) << eres.error().message;
  ASSERT_TRUE(eres->effective_compile_opts.timescale_override.has_value());
  EXPECT_EQ(eres->effective_compile_opts.timescale_override->unit_exp, -12);
  EXPECT_EQ(eres->effective_compile_opts.timescale_override->precision_exp, -15);

  auto loaded = frontend::LoadElaboratedSnapshot(snap_path);
  ASSERT_TRUE(loaded.has_value()) << loaded.error().message;
  ASSERT_TRUE(loaded->effective_compile_opts.timescale_override.has_value());
  EXPECT_EQ(loaded->effective_compile_opts.timescale_override->unit_exp, -12);
  EXPECT_EQ(loaded->effective_compile_opts.timescale_override->precision_exp, -15);
  EXPECT_EQ(loaded->design.timescale.unit_exp, -12);
  EXPECT_EQ(loaded->design.timescale.precision_exp, -15);
}

TEST(CoreFrontendHardeningTest, IpProtect1735WordBoundaryAndUnprotectedSuggestions) {
  frontend::CompileResult res;
  Diagnostic d_unprot;
  d_unprot.severity = DiagnosticSeverity::kError;
  d_unprot.message = "passkey skeyboard skey error";
  d_unprot.span.file_path = "tb.sv";
  d_unprot.suggestions = {"did you mean 'passkey'?"};
  res.diagnostics.Emit(std::move(d_unprot));

  Diagnostic d_prot;
  d_prot.severity = DiagnosticSeverity::kError;
  d_prot.message = "internal skey fault";
  d_prot.span.file_path = "ip.svp";
  d_prot.suggestions = {"secret_suggestion"};
  res.diagnostics.Emit(std::move(d_prot));

  frontend::ProtectedEnvelopeMeta env;
  env.file_path = "ip.svp";
  env.sensitive_tokens = {"skey"};
  frontend::FinalizeProtectedCompilation(res, {env}, {});

  const auto& diags = res.diagnostics.Diagnostics();
  ASSERT_EQ(diags.size(), 2u);
  // Word-boundary redaction: `passkey` and `skeyboard` stay intact, standalone `skey` is redacted.
  EXPECT_NE(diags[0].message.find("passkey"), std::string::npos);
  EXPECT_NE(diags[0].message.find("skeyboard"), std::string::npos);
  EXPECT_NE(diags[0].message.find("<protected>"), std::string::npos);
  ASSERT_EQ(diags[0].suggestions.size(), 1u);
  EXPECT_EQ(diags[0].suggestions[0], "did you mean 'passkey'?");
  // Protected-file diagnostic suggestions are cleared.
  EXPECT_TRUE(diags[1].suggestions.empty());
}

TEST(CoreFrontendHardeningTest, ConfigLibMapBlockCommentAdjacentToToken) {
  ScopedTempDir tmp("libmap");
  const auto leaf_file = tmp.path / "leaf.sv";
  const auto top_file = tmp.path / "top.sv";
  const auto map_file = tmp.path / "lib.map";
  {
    std::ofstream f(leaf_file);
    f << "module leaf(output logic [7:0] y); assign y = 8'h42; endmodule\n";
  }
  {
    std::ofstream f(top_file);
    f << "module top; logic [7:0] y; leaf u0(.y(y)); initial #1 $display(\"y=%h\", y); endmodule\n";
  }
  {
    std::ofstream f(map_file);
    f << "library mylib/*comment*/ " << leaf_file.filename().string() << ";\n";
  }
  frontend::CompileOptions opts;
  opts.libmap_files.push_back(map_file);
  opts.lib_search_order = {"work", "mylib"};
  auto compiled = frontend::CompileFilesWithDiagnostics({top_file}, opts);
  ASSERT_FALSE(compiled.diagnostics.HasErrors())
      << (compiled.diagnostics.Empty() ? "" : compiled.diagnostics.Diagnostics().front().message);
  ASSERT_TRUE(compiled.design.has_value());
}

TEST(CoreFrontendHardeningTest, BitsOnMultiDimPackedAndStructArraysSimulation) {
  const std::string out = RunAndCaptureStdout(R"(
typedef struct packed {
  logic [3:0]  tag;
  logic [11:0] payload;
} inner_t;

typedef struct packed {
  inner_t     lane;
  logic [7:0] meta;
} outer_t;

module top;
  logic [2:0][4:1][15:0] a3d;
  outer_t [3:0]          parr;
  outer_t [1:0][2:0]     parr2d;
  outer_t                uarr [3:0];

  localparam int W_A3D_0      = $bits(a3d[0]);
  localparam int W_A3D_0_1    = $bits(a3d[0][1]);
  localparam int W_A3D_0_1_2  = $bits(a3d[0][1][2]);
  localparam int W_PARR_PAY   = $bits(parr[0].lane.payload);
  localparam int W_PARR_SLICE = $bits(parr[2:1]);
  localparam int W_PARR2D_TAG = $bits(parr2d[1][2].lane.tag);
  localparam int W_UARR       = $bits(uarr);
  localparam int W_UARR_PAY   = $bits(uarr[0].lane.payload);

  logic [$bits(parr[0].lane.payload)-1:0] bus = 12'hA5C;
  initial begin
    $display("%0d,%0d,%0d,%0d,%0d,%0d,%0d,%0d,%0d,%h",
             W_A3D_0, W_A3D_0_1, W_A3D_0_1_2, W_PARR_PAY, W_PARR_SLICE,
             W_PARR2D_TAG, W_UARR, W_UARR_PAY, $bits(bus), bus);
  end
endmodule
)");
  EXPECT_EQ(out, "64,16,1,12,48,4,96,12,12,a5c\n");
}

TEST(CoreFrontendHardeningTest, MaxMacroDepthDefaultAndLimit) {
  std::string src = "`define M128 77\n";
  for (int i = 127; i >= 0; --i) {
    src += "`define M" + std::to_string(i) + " `M" + std::to_string(i + 1) + "\n";
  }
  src += "module top; initial $display(\"v=%0d\", `M0); endmodule\n";

  // Default max_macro_depth (512) compiles & runs a 128-deep macro chain cleanly.
  EXPECT_EQ(RunAndCaptureStdout(src), "v=77\n");

  // Explicitly capping max_macro_depth below 128 rejects cleanly.
  frontend::CompileOptions tight;
  tight.max_macro_depth = 32u;
  auto res = frontend::CompileStringWithDiagnostics("tight_macro.sv", src, tight);
  EXPECT_TRUE(res.diagnostics.HasErrors());
}

TEST(CoreFrontendHardeningTest, FlyweightUnitScopeNoPerInstanceParamDuplication) {
  std::string src;
  src.reserve(64u * 1024u);
  for (int i = 0; i < 1000; ++i) {
    src += "localparam int UP_" + std::to_string(i) + " = " + std::to_string(i + 1) + ";\n";
  }
  src += "typedef logic [7:0] u_byte_t;\n";
  src += R"(
module leaf #(parameter int K = UP_7) (output logic [7:0] q);
  localparam int LOCAL_ONLY = UP_999 + K;
  assign q = LOCAL_ONLY[7:0];
endmodule
module grp;
  logic [7:0] q [0:7];
  genvar i;
  generate
    for (i = 0; i < 8; i = i + 1) begin : g_l
      leaf u_l(.q(q[i]));
    end
  endgenerate
endmodule
module top;
  genvar j;
  generate
    for (j = 0; j < 64; j = j + 1) begin : g_g
      grp u_g();
    end
  endgenerate
  initial #1 $display("done=%0d", UP_999);
endmodule
)";

  auto compiled = frontend::CompileStringWithDiagnostics("flyweight_sim.sv", src);
  ASSERT_FALSE(compiled.diagnostics.HasErrors())
      << (compiled.diagnostics.Empty() ? "" : compiled.diagnostics.Diagnostics().front().message);
  ASSERT_TRUE(compiled.design.has_value());

  // Verify leaf scopes do NOT duplicate the 1,000 `$unit` params into `SimScope::localparams`.
  size_t leaf_scopes = 0u;
  for (const ir::SimScope& sc : compiled.design->scopes) {
    if (sc.module_name == "leaf") {
      ++leaf_scopes;
      EXPECT_LE(sc.localparams.size(), 4u);
    }
  }
  EXPECT_EQ(leaf_scopes, 512u);
}

}  // namespace
