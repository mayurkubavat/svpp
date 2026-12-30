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
#include "svpp/sim/ir_cache_codegen.hpp"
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
  EXPECT_NE(sarif.find("1.15.0"), std::string::npos);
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
    st.lhs = ir::IrLvalue{.target = ir::SignalLval{
                              .signal = SignalId(0),
                              .slice = ir::BitSliceTarget{.lsb = bit, .width = 1},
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

TEST(CoreFrontendHardeningTest, TimeLiteralConstEvalAndStructFillPatternSimulation) {
  const std::string out_ps = RunAndCaptureStdout(R"(
module top;
  timeunit 1ps;
  timeprecision 1ps;
  localparam realtime SKEW = 2ps;
  initial $display("ps=%.3f", SKEW);
endmodule
)");
  EXPECT_EQ(out_ps, "ps=2.000\n");

  const std::string out_ns = RunAndCaptureStdout(R"(
typedef struct packed {
  logic [15:0] a;
  logic [7:0]  b;
  logic [3:0]  c;
} fill_s;

module top;
  timeunit 1ns;
  timeprecision 1ps;
  localparam realtime SKEW_NS = 2ps;
  localparam time T = 2ns;
  localparam fill_s P_FILL = '{a: '1, default: '0};
  fill_s r_fill;
  assign r_fill = '{a: '1, c: '1, default: '0};
  initial begin
    #1;
    $display("ns=%.3f t=%0d p=%h_%h_%h r=%h_%h_%h",
             SKEW_NS, T, P_FILL.a, P_FILL.b, P_FILL.c, r_fill.a, r_fill.b, r_fill.c);
  end
endmodule
)");
  EXPECT_EQ(out_ns, "ns=0.002 t=2 p=ffff_00_0 r=ffff_00_f\n");
}

TEST(CoreFrontendHardeningTest, MultiDimPackedIndexedAndRangeSliceSimulation) {
  const std::string out = RunAndCaptureStdout(R"(
typedef struct packed {
  logic [7:0]       hdr;
  logic [0:3][15:0] lanes;
  logic [5:2][7:0]  nz;
  logic [7:0]       trl;
} pkt_t;
module sink512(input logic [511:0] din, output logic [31:0] lo_word, output logic [31:0] hi_word);
  assign lo_word = din[31:0];
  assign hi_word = din[511:480];
endmodule
module top;
  logic [3:0][255:0]     bus;
  logic                  half = 1'b0;
  logic [31:0]           port_lo, port_hi;
  logic [511:0]          rng_rd, minus_rd;
  logic [0:3][15:0]      asc_bus;
  logic [5:2][15:0]      nz_arr;
  logic [1:0][7:0]       a2;
  logic [1:0][3:0][7:0]  a3d;
  logic [1:0][7:4]       nz2d;
  logic [1:0][0:3]       asc2d;
  logic [1:0]            sel = 2'b01, ua = 2'd3, ub = 2'd2;
  logic [7:0]            v8 = 8'b1100_0100;
  pkt_t                  p;
  int                    idx, di, dj, k;
  logic [31:0]           asc_rd;
  sink512 u_sink(.din(bus[half*2 +: 2]), .lo_word(port_lo), .hi_word(port_hi));
  initial begin
    static logic [1:0][1:0][7:0] st3d = 32'h0;
    bus[0] = {32'h0A00_0001, 192'h0, 32'h0000_010A};
    bus[1] = {32'h1B00_0002, 192'h0, 32'h0000_021B};
    bus[2] = {32'h2C00_0003, 192'h0, 32'h0000_032C};
    bus[3] = {32'h3D00_0004, 192'h0, 32'h0000_043D};
    half = 1'b0; #1;
    $display("h0=%h_%h b=%0d_%0d", port_hi, port_lo, $bits(bus[half*2 +: 2]), $bits(bus[3:2]));
    $display("sd=%h_%h_%h_%h_%b oob=%0d", bus[~sel][15:0], bus[ua+ub][15:0], bus[ub-ua][15:0],
             bus['1][15:0], v8[~sel -: 2], (^bus[64'h0100_0000_0000_0000] === 1'bx));
    bus[64'h0100_0000_0000_0000] = 256'hDEAD;
    half = 1'b1; #1;
    rng_rd = bus[3:2]; minus_rd = bus[3 -: 2];
    $display("h1=%h_%h rng=%h_%h eq=%0d",
             port_hi, port_lo, rng_rd[511:480], rng_rd[31:0], (rng_rd === minus_rd));
    bus[half*2 +: 2] = {32'hDEAD_BEEF, 448'h0, 32'hCAFE_BABE}; #1;
    $display("wr=%h_%h keep=%h", port_hi, port_lo, bus[0][31:0]);
    asc_bus = {16'hA000, 16'hB111, 16'hC222, 16'hD333};
    idx = 1; asc_rd = asc_bus[idx +: 2]; asc_bus[idx +: 2] = 32'h5566_7788;
    $display("asc=%h %h_%h_%h_%h", asc_rd, asc_bus[0], asc_bus[1], asc_bus[2], asc_bus[3]);
    a2 = {8'hAA, 8'h55}; a2[0][20 +: 4] = 4'hF; a2[1][3 -: 8] = 8'hC3;
    a3d = 64'h1122_3344_5566_7788; a3d[0][4] = 8'hFF; a3d[1][-1] = 8'hFF;
    di = 0; dj = 4; a3d[di][dj] = 8'hEE; di = 1; dj = -1; a3d[di][dj] = 8'hDD;
    p = '{hdr: 8'hE1, lanes: 64'h1000_2000_3000_4000, nz: 32'hA5A4_A3A2, trl: 8'h99};
    idx = 1; k = 4; $display("pf=%h_%h", p.lanes[idx], p.nz[k]);
    idx = 2; p.lanes[idx] = 16'h7777; k = 3; p.nz[k] = 8'hBB;
    p.lanes[3 +: 2] = 32'hAABB_CCDD; p.nz[5 +: 2] = 16'h1234;
    nz_arr = 64'h5555_4444_3333_2222; nz_arr[3] = 16'hCAFE;
    nz2d = 8'h0; nz2d[0][4] = 1'b1; k = 5; nz2d[0][k] = 1'b1; k = 8; nz2d[0][k] = 1'b1; nz2d[1][7] = 1'b1;
    asc2d = 8'h0; asc2d[0][1] = 1'b1; k = 2; asc2d[0][k] = 1'b1; k = -1; asc2d[0][k] = 1'b1; asc2d[1][3] = 1'b1;
    st3d[1][0] = 8'h7E;
    $display("cl=%h_%0d p=%h_%h_%h_%h_%h_%h nz=%h_%h sb=%h_%h st=%0d_%h",
             a2, (a3d === 64'h1122_3344_5566_7788), p.hdr, p.lanes[2], p.lanes[3], p.nz[5],
             p.nz[3], p.trl, nz_arr[5:4], nz_arr[3], nz2d, asc2d, $bits(st3d[1][0]), st3d[1][0]);
  end
endmodule
)");
  EXPECT_EQ(out,
            "h0=1b000002_0000010a b=512_512\n"
            "sd=032c_021b_043d_021b_10 oob=1\n"
            "h1=3d000004_0000032c rng=3d000004_0000032c eq=1\n"
            "wr=deadbeef_cafebabe keep=0000010a\n"
            "asc=b111c222 a000_5566_7788_d333\n"
            "pf=2000_a4\n"
            "cl=ac55_1 p=e1_7777_aabb_34_bb_99 nz=55554444_cafe sb=83_16 st=8_7e\n");
}

TEST(CoreFrontendHardeningTest, Wave3AIrCompactionAndPathIdIndexRoundTrip) {
  static_assert(sizeof(ir::IrExpr) <= 136, "IrExpr size regression");
  static_assert(sizeof(ir::IrLvalue) <= 64, "IrLvalue size regression");
  static_assert(sizeof(ir::IrStmt) <= 112, "IrStmt size regression");
  EXPECT_LE(sizeof(ir::IrExpr), 136u);
  EXPECT_LE(sizeof(ir::IrLvalue), 64u);
  EXPECT_LE(sizeof(ir::IrStmt), 112u);

  // Stress `PathIdIndex` growth, rehash, vector reallocation, and duplicate handling.
  ir::SimDesign design;
  constexpr uint32_t kCount = 300u;
  for (uint32_t i = 0u; i < kCount; ++i) {
    const ScopeId sc(i);
    design.scopes.push_back(ir::SimScope{
        .id = sc,
        .name = "u_" + std::to_string(i),
        .full_path = "top.u_" + std::to_string(i),
        .module_name = "m",
    });
    design.InsertScopePath(sc);

    const SignalId sid(i);
    design.signals.push_back(ir::SimSignal{
        .id = sid,
        .scope = sc,
        .name = "sig_" + std::to_string(i),
        .full_path = "top.u_" + std::to_string(i) + ".sig_" + std::to_string(i),
        .width = 8u,
        .init_val = Logic4::Zero(8u, false),
    });
    design.InsertSignalPath(sid);

    const ArrayId aid(i);
    design.arrays.push_back(ir::SimArray{
        .id = aid,
        .scope = sc,
        .name = "arr_" + std::to_string(i),
        .full_path = "top.u_" + std::to_string(i) + ".arr_" + std::to_string(i),
        .elem_width = 8u,
        .dims = {ir::ArrayDimInfo{.left = 0, .right = 3, .count = 4u}},
        .total_elems = 4u,
        .elem_init = Logic4::Zero(8u, false),
    });
    design.InsertArrayPath(aid);
  }
  for (uint32_t i = 0u; i < kCount; ++i) {
    EXPECT_EQ(design.FindScope("top.u_" + std::to_string(i)), ScopeId(i));
    EXPECT_EQ(design.FindSignal("top.u_" + std::to_string(i) + ".sig_" + std::to_string(i)),
              SignalId(i));
    EXPECT_EQ(design.FindArray("top.u_" + std::to_string(i) + ".arr_" + std::to_string(i)),
              ArrayId(i));
  }
  EXPECT_EQ(design.FindScope("top.missing"), std::nullopt);
  EXPECT_EQ(design.FindSignal("top.u_0.missing"), std::nullopt);
  EXPECT_EQ(design.FindArray("top.u_0.missing"), std::nullopt);

  // Verify `.ircache` round-trip rebuilds compact path indices accurately.
  ScopedTempDir tmp("wave3a_ircache");
  const auto cache_path = tmp.path / "design.ircache";
  const auto saved = sim::SaveSimDesignCache(design, cache_path, "wave3a_fp");
  ASSERT_TRUE(saved.has_value()) << saved.error().Format();
  const auto loaded = sim::LoadSimDesignCache(cache_path, "wave3a_fp");
  ASSERT_TRUE(loaded.has_value()) << loaded.error().Format();
  for (uint32_t i = 0u; i < kCount; ++i) {
    EXPECT_EQ(loaded->FindScope("top.u_" + std::to_string(i)), ScopeId(i));
    EXPECT_EQ(loaded->FindSignal("top.u_" + std::to_string(i) + ".sig_" + std::to_string(i)),
              SignalId(i));
    EXPECT_EQ(loaded->FindArray("top.u_" + std::to_string(i) + ".arr_" + std::to_string(i)),
              ArrayId(i));
  }
  EXPECT_EQ(loaded->FindSignal("top.u_0.missing"), std::nullopt);
}

TEST(CoreFrontendHardeningTest, Wave3AZeroCopyScopeTypesAndOwnedPoolPaths) {
  // Exercises:
  //  - Borrowed `&esig.type` for plain signals/ports
  //  - `owned_types_` pooled normalized unpacked-struct signal (`NormalizeUnpackedStructLayout`)
  //  - Non-ANSI implicit net port and body-completed port (`esig_is_borrowed = false`)
  //  - Implicit net allocation (`AllocateImplicitNets`, `esig_is_borrowed = false`)
  //  - Block-local static array (`BindBlockArray`, `esig_is_borrowed = false`)
  //  - `ref` port binding (`TryBindRefPort`)
  const std::string out = RunAndCaptureStdout(R"(
typedef struct {
  logic [7:0] hdr;
  logic [15:0] words [2];
} unpacked_pkt_t;

module non_ansi_leaf(a, b, y);
  input a;
  input [7:0] b;
  output [7:0] y;
  reg [7:0] y;
  always @(*) y = b + {7'd0, a};
endmodule

module ref_bumper(ref logic [7:0] target);
  initial begin
    #2;
    target = target + 8'd5;
  end
endmodule

module top;
  unpacked_pkt_t pkt;
  logic [7:0] ref_val = 8'd10;
  logic [7:0] leaf_y;
  assign imp_net = 1'b1;

  non_ansi_leaf u_leaf(.a(imp_net), .b(8'h20), .y(leaf_y));
  ref_bumper u_ref(.target(ref_val));

  initial begin
    static logic [7:0] blk_arr [2] = '{8'h11, 8'h22};
    pkt.hdr = 8'hA5;
    pkt.words[0] = 16'h1234;
    pkt.words[1] = 16'h5678;
    #5;
    $display("pkt=%h_%h_%h leaf=%h ref=%0d blk=%h_%h",
             pkt.hdr, pkt.words[0], pkt.words[1], leaf_y, ref_val, blk_arr[0], blk_arr[1]);
  end
endmodule
)");
  EXPECT_EQ(out, "pkt=a5_1234_5678 leaf=21 ref=15 blk=11_22\n");
}

TEST(CoreFrontendHardeningTest, Wave3BIeeeCastFoldingAndEvaluationExactness) {
  constexpr std::string_view kSv = R"sv(
module top;
  localparam int ID = 7;
  time t_neg1;
  time t_s4;
  logic [63:0] sum64;
  logic [15:0] eq16;
  logic [63:0] not64;
  logic [15:0] neg16;
  logic [31:0] hash32;

  always_comb begin
    hash32 = 32'(ID * 2654435761);
  end

  initial begin
    t_neg1 = time'(-1);
    t_s4   = time'(4'sd15);
    sum64  = 64'(32'hFFFF_FFFF + 32'h1);
    eq16   = 16'((4'hF + 4'h1) == 4'h0);
    not64  = 64'(~32'h0);
    neg16  = 16'(-4'd1);
    #1;
    $display("CAST:t1=%016h:ts4=%016h:sum=%016h:eq=%04h:not=%016h:neg=%04h:h=%08h",
             t_neg1, t_s4, sum64, eq16, not64, neg16, hash32);
    $finish;
  end
endmodule
)sv";

  auto compiled = frontend::CompileStringWithDiagnostics("wave3b_cast.sv", std::string(kSv));
  ASSERT_FALSE(compiled.diagnostics.HasErrors())
      << (compiled.diagnostics.Empty() ? "" : compiled.diagnostics.Diagnostics().front().message);
  ASSERT_TRUE(compiled.design.has_value());

  // Verify `32'(ID * 2654435761)` in `always_comb` folded into a single 32-bit `ConstExpr`.
  bool saw_folded_const = false;
  for (const ir::SimProcess& proc : compiled.design->processes) {
    if (proc.kind != ir::SimProcessKind::kAlwaysComb || proc.body == nullptr) {
      continue;
    }
    const auto* blk = std::get_if<ir::BlockIrStmt>(&proc.body->node);
    const ir::IrStmt* first =
        (blk != nullptr && !blk->stmts.empty()) ? blk->stmts[0].get() : proc.body.get();
    if (const auto* asgn =
            (first != nullptr) ? std::get_if<ir::AssignIrStmt>(&first->node) : nullptr;
        asgn != nullptr && asgn->rhs != nullptr) {
      if (const auto* c = std::get_if<ir::ConstExpr>(&asgn->rhs->node);
          c != nullptr && c->value.Width() == 32u) {
        saw_folded_const = true;
      }
    }
  }
  EXPECT_TRUE(saw_folded_const);

  sim::Kernel kernel(*compiled.design);
  auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().message;
  // (7 * 2654435761) mod 2^32 = 0x538453d7.
  EXPECT_NE(res->stdout_text.find("CAST:t1=ffffffffffffffff:ts4=ffffffffffffffff:"
                                  "sum=0000000100000000:eq=0001:not=ffffffffffffffff:"
                                  "neg=ffff:h=538453d7"),
            std::string::npos)
      << res->stdout_text;
}

TEST(CoreFrontendHardeningTest, Wave3BVarInitBeforeStaticEdgeAndDynamicVifEvent) {
  // Exercises IEEE 1800-2023 §6.8:
  //  1. Non-constant `logic clk = init_one();` runs BEFORE `always_ff @(posedge clk)` pre-arming
  //     so no spurious t=0 posedge fires (`cnt` remains 0 until an explicit 0->1 clock transition).
  //  2. `virtual my_bus_if vif = u_if;` initializes BEFORE `always @(posedge vif.clk)` runs, and
  //     removing dynamic-event hoisting allows `initial vif2 = u_if;` to precede `always @(posedge
  //     vif2.clk)` without deadlocking on a null virtual interface.
  const std::string out = RunAndCaptureStdout(R"(
interface my_bus_if;
  logic       clk;
  logic [7:0] data;
endinterface

module top;
  function automatic logic init_one();
    return 1'b1;
  endfunction

  my_bus_if u_if();
  logic clk = init_one();
  int   cnt = 0;

  virtual my_bus_if vif = u_if;
  logic [7:0] seen1 = 8'h00;

  virtual my_bus_if vif2;
  logic [7:0] seen2 = 8'h00;

  always_ff @(posedge clk) begin
    cnt <= cnt + 1;
  end

  always @(posedge vif.clk) begin
    seen1 <= vif.data;
  end

  initial begin
    vif2 = u_if;
  end

  always @(posedge vif2.clk) begin
    seen2 <= vif2.data;
  end

  initial begin
    u_if.clk = 1'b0;
    u_if.data = 8'hA5;
    #1;
    $display("INIT:cnt=%0d:clk=%b", cnt, clk);
    clk = 1'b0;
    #1;
    clk = 1'b1;
    u_if.clk = 1'b1;
    #1;
    $display("EDGE:cnt=%0d:s1=%h:s2=%h", cnt, seen1, seen2);
    $finish;
  end
endmodule
)");
  EXPECT_NE(out.find("INIT:cnt=0:clk=1"), std::string::npos) << out;
  EXPECT_NE(out.find("EDGE:cnt=1:s1=a5:s2=a5"), std::string::npos) << out;
}

}  // namespace
