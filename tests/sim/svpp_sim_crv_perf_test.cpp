// =============================================================================
// tests/sim/svpp_sim_crv_perf_test.cpp — Pure-IR/Sim/CRAVE Performance &
// Correctness Regression Suite (Zero `svpp_frontend` Dependency)
// =============================================================================

#include <gtest/gtest.h>

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <memory>
#include <set>
#include <string>
#include <string_view>
#include <tuple>
#include <vector>

#include "svpp/base/logic4.hpp"
#include "svpp/base/state_buffer.hpp"
#include "svpp/ir/crv.hpp"
#include "svpp/ir/design.hpp"
#include "svpp/sim/kernel.hpp"

#ifdef SVPP_HAS_CRAVE
#include "svpp/crave/crave_solver.hpp"
#endif

namespace {

using namespace svpp;
using namespace svpp::ir;
using namespace svpp::sim;

IrExprPtr MakeConst(uint64_t val, uint32_t width = 32, bool is_signed = false) {
  return std::make_unique<IrExpr>(IrExpr{
      .node = ConstExpr{.value = Logic4::FromU64(width, val, is_signed)},
      .loc = SourceLoc::Unknown(),
  });
}

IrExprPtr MakeSigRead(SignalId sid) {
  return std::make_unique<IrExpr>(IrExpr{
      .node = SignalReadExpr{.signal = sid},
      .loc = SourceLoc::Unknown(),
  });
}

IrExprPtr MakeLocalRead(uint32_t slot, uint32_t width = 32, bool is_signed = true) {
  return std::make_unique<IrExpr>(IrExpr{
      .node = LocalReadExpr{.slot = slot, .width = width, .is_signed = is_signed},
      .loc = SourceLoc::Unknown(),
  });
}

IrExprPtr MakeBin(IrBinaryOp op, IrExprPtr lhs, IrExprPtr rhs) {
  return std::make_unique<IrExpr>(IrExpr{
      .node = BinaryIrExpr{.op = op, .lhs = std::move(lhs), .rhs = std::move(rhs)},
      .loc = SourceLoc::Unknown(),
  });
}

IrExprPtr MakeUnary(IrUnaryOp op, IrExprPtr operand) {
  return std::make_unique<IrExpr>(IrExpr{
      .node = UnaryIrExpr{.op = op, .operand = std::move(operand)},
      .loc = SourceLoc::Unknown(),
  });
}

IrStmtPtr MakeSigAssign(SignalId sid, uint32_t width, IrExprPtr rhs, bool nba = false) {
  return std::make_unique<IrStmt>(IrStmt{
      .node =
          AssignIrStmt{
              .non_blocking = nba,
              .lhs =
                  IrLvalue{.target = SignalLval{.signal = sid}, .width = width, .is_signed = false},
              .rhs = std::move(rhs),
          },
      .loc = SourceLoc::Unknown(),
  });
}

IrStmtPtr MakeLocalAssign(uint32_t slot, uint32_t width, bool is_signed, IrExprPtr rhs) {
  return std::make_unique<IrStmt>(IrStmt{
      .node =
          AssignIrStmt{
              .non_blocking = false,
              .lhs = IrLvalue{.target =
                                  LocalLval{.slot = slot, .width = width, .is_signed = is_signed},
                              .width = width,
                              .is_signed = is_signed},
              .rhs = std::move(rhs),
          },
      .loc = SourceLoc::Unknown(),
  });
}

IrStmtPtr MakeBlock(std::vector<IrStmtPtr> stmts) {
  return std::make_unique<IrStmt>(IrStmt{
      .node = BlockIrStmt{.stmts = std::move(stmts)},
      .loc = SourceLoc::Unknown(),
  });
}

SignalId AddSig(SimDesign& d, ScopeId sc, std::string name, uint32_t width, uint64_t init = 0) {
  const SignalId id(static_cast<uint32_t>(d.signals.size()));
  std::string full = "top." + name;
  d.signals.push_back(SimSignal{
      .id = id,
      .scope = sc,
      .name = std::move(name),
      .full_path = full,
      .width = width,
      .is_signed = false,
      .four_state = true,
      .init_val = Logic4::FromU64(width, init, false),
  });
  d.InsertSignalPath(id);
  return id;
}

TEST(SvppSimCrvPerfTest, BenchFindSignalLookup) {
  SimDesign d;
  d.scopes.push_back(SimScope{.id = ScopeId(0), .name = "top", .full_path = "top"});
  d.InsertScopePath(ScopeId(0));

  std::vector<std::string> names;
  names.reserve(512);
  for (uint32_t i = 0; i < 512; ++i) {
    std::string nm = "u_sub_block_alpha_beta_gamma.sig_" + std::to_string(i);
    (void)AddSig(d, ScopeId(0), nm, 32);
    names.push_back("top." + nm);
  }

  uint64_t acc = 0;
  const auto t0 = std::chrono::steady_clock::now();
  for (int rep = 0; rep < 2000; ++rep) {
    for (const std::string& full : names) {
      const auto found = d.FindSignal(std::string_view(full));
      if (found.has_value()) {
        acc += found->raw;
      }
    }
  }
  const auto dt_us =
      std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0)
          .count();
  EXPECT_GT(acc, 0u);
  std::printf("[BENCH] FindSignal (1.024M lookups): %.2f ms\n",
              static_cast<double>(dt_us) / 1000.0);
}

TEST(SvppSimCrvPerfTest, BenchPreponedSkipLargeArray) {
  SimDesign d;
  d.scopes.push_back(SimScope{.id = ScopeId(0), .name = "top", .full_path = "top"});
  d.InsertScopePath(ScopeId(0));

  const SignalId clk = AddSig(d, ScopeId(0), "clk", 1, 0);
  const SignalId cnt = AddSig(d, ScopeId(0), "cnt", 32, 0);

  // Large 65,536-word unpacked memory array (512 KiB across val+xz planes).
  d.arrays.push_back(SimArray{
      .id = ArrayId(0),
      .scope = ScopeId(0),
      .name = "mem",
      .full_path = "top.mem",
      .elem_width = 32,
      .elem_signed = false,
      .elem_four_state = true,
      .dims = {ArrayDimInfo{.left = 0, .right = 65535, .count = 65536}},
      .total_elems = 65536,
      .elem_init = Logic4::Zero(32, false),
  });
  d.InsertArrayPath(ArrayId(0));

  // Process 0: `always #5 clk = ~clk;`
  {
    auto body = std::make_unique<IrStmt>(IrStmt{
        .node = DelayIrStmt{.delay = MakeConst(5, 64),
                            .body = MakeSigAssign(clk, 1,
                                                  MakeUnary(IrUnaryOp::kBitNot, MakeSigRead(clk)))},
        .loc = SourceLoc::Unknown(),
    });
    d.processes.push_back(SimProcess{
        .id = ProcessId(0),
        .scope = ScopeId(0),
        .kind = SimProcessKind::kAlways,
        .body = std::move(body),
    });
  }

  // Process 1: `always_ff @(posedge clk) cnt <= cnt + 1;`
  {
    auto body = std::make_unique<IrStmt>(IrStmt{
        .node =
            EventWaitIrStmt{
                .events = {Sensitivity{.signal = clk, .edge = IrEdge::kPosedge}},
                .body = MakeSigAssign(
                    cnt, 32, MakeBin(IrBinaryOp::kAdd, MakeSigRead(cnt), MakeConst(1)), true),
            },
        .loc = SourceLoc::Unknown(),
    });
    d.processes.push_back(SimProcess{
        .id = ProcessId(1),
        .scope = ScopeId(0),
        .kind = SimProcessKind::kAlwaysFf,
        .body = std::move(body),
    });
  }

  // Process 2: `initial begin #50000; $finish; end` (5,000 posedges / 10,000 time steps)
  {
    auto fin = std::make_unique<IrStmt>(IrStmt{
        .node = FinishIrStmt{.is_stop = false},
        .loc = SourceLoc::Unknown(),
    });
    auto body = std::make_unique<IrStmt>(IrStmt{
        .node = DelayIrStmt{.delay = MakeConst(50000, 64), .body = std::move(fin)},
        .loc = SourceLoc::Unknown(),
    });
    d.processes.push_back(SimProcess{
        .id = ProcessId(2),
        .scope = ScopeId(0),
        .kind = SimProcessKind::kInitial,
        .body = std::move(body),
    });
  }

  const auto t0 = std::chrono::steady_clock::now();
  Kernel k(d);
  auto r = k.Run();
  const auto dt_us =
      std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0)
          .count();
  ASSERT_TRUE(r.has_value()) << r.error().Format();
  EXPECT_EQ(k.State().ReadEffective(cnt)->ToU64().value_or(0), 5000u);
  std::printf("[BENCH] PreponedSkipLargeArray (64K mem, 10K timesteps): %.2f ms\n",
              static_cast<double>(dt_us) / 1000.0);
}

TEST(SvppSimCrvPerfTest, BenchProceduralHotLoopAndTasks) {
  SimDesign d;
  d.scopes.push_back(SimScope{.id = ScopeId(0), .name = "top", .full_path = "top"});
  d.InsertScopePath(ScopeId(0));

  const SignalId acc = AddSig(d, ScopeId(0), "acc", 32, 0);

  // Task 0: `task bump(input int x); acc = acc ^ (x + 1); endtask`
  {
    SimSubprogram sub;
    sub.id = 0;
    sub.full_path = "top.bump";
    sub.is_task = true;
    sub.is_automatic = true;
    sub.owner_scope = ScopeId(0);
    sub.locals.push_back(
        LocalSlotMeta{.name = "x", .width = 32, .is_signed = true, .four_state = false});
    sub.args.push_back(SubprogramArgMeta{
        .name = "x", .dir = ArgDir::kInput, .local_slot = 0, .width = 32, .is_signed = true});
    sub.body.push_back(MakeSigAssign(
        acc, 32,
        MakeBin(IrBinaryOp::kBitXor, MakeSigRead(acc),
                MakeBin(IrBinaryOp::kAdd, MakeLocalRead(0, 32, true), MakeConst(1, 32, true)))));
    d.subprograms.push_back(std::move(sub));
  }

  // Process 0: `initial begin for (int i = 0; i < 40000; i = i + 1) begin bump(i); acc = acc + 3;
  // end $finish; end`
  {
    std::vector<IrStmtPtr> loop_body;
    {
      std::vector<IrExprPtr> call_args;
      call_args.push_back(MakeLocalRead(0, 32, true));
      std::vector<std::optional<IrLvalue>> arg_lvals(1);
      loop_body.push_back(std::make_unique<IrStmt>(IrStmt{
          .node = TaskCallIrStmt{.subprogram_id = 0,
                                 .args = std::move(call_args),
                                 .arg_lvals = std::move(arg_lvals)},
          .loc = SourceLoc::Unknown(),
      }));
    }
    loop_body.push_back(
        MakeSigAssign(acc, 32, MakeBin(IrBinaryOp::kAdd, MakeSigRead(acc), MakeConst(3, 32))));

    std::vector<IrStmtPtr> init_stmts;
    init_stmts.push_back(MakeLocalAssign(0, 32, true, MakeConst(0, 32, true)));
    std::vector<IrStmtPtr> step_stmts;
    step_stmts.push_back(MakeLocalAssign(
        0, 32, true,
        MakeBin(IrBinaryOp::kAdd, MakeLocalRead(0, 32, true), MakeConst(1, 32, true))));

    std::vector<IrStmtPtr> top_stmts;
    top_stmts.push_back(std::make_unique<IrStmt>(IrStmt{
        .node =
            ForIrStmt{
                .init = std::move(init_stmts),
                .cond = MakeBin(IrBinaryOp::kLt, MakeLocalRead(0, 32, true),
                                MakeConst(40000, 32, true)),
                .step = std::move(step_stmts),
                .body = MakeBlock(std::move(loop_body)),
            },
        .loc = SourceLoc::Unknown(),
    }));
    top_stmts.push_back(std::make_unique<IrStmt>(IrStmt{
        .node = FinishIrStmt{.is_stop = false},
        .loc = SourceLoc::Unknown(),
    }));

    SimProcess proc;
    proc.id = ProcessId(0);
    proc.scope = ScopeId(0);
    proc.kind = SimProcessKind::kInitial;
    proc.locals.push_back(
        LocalSlotMeta{.name = "i", .width = 32, .is_signed = true, .four_state = false});
    proc.body = MakeBlock(std::move(top_stmts));
    d.processes.push_back(std::move(proc));
  }

  const auto t0 = std::chrono::steady_clock::now();
  Kernel k(d);
  auto r = k.Run();
  const auto dt_us =
      std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0)
          .count();
  ASSERT_TRUE(r.has_value()) << r.error().Format();
  uint32_t expected = 0;
  for (uint32_t i = 0; i < 40000; ++i) {
    expected ^= (i + 1u);
    expected += 3u;
  }
  EXPECT_EQ(k.State().ReadEffective(acc)->ToU64().value_or(0), expected);
  std::printf("[BENCH] ProceduralHotLoopAndTasks (40K iters): %.2f ms\n",
              static_cast<double>(dt_us) / 1000.0);
}

TEST(SvppSimCrvPerfTest, BenchForkJoinManyProcs) {
  SimDesign d;
  d.scopes.push_back(SimScope{.id = ScopeId(0), .name = "top", .full_path = "top"});
  d.InsertScopePath(ScopeId(0));

  const SignalId dummy = AddSig(d, ScopeId(0), "dummy", 1, 0);
  const SignalId done_cnt = AddSig(d, ScopeId(0), "done_cnt", 32, 0);

  // 1,500 background processes blocked on `@(posedge dummy)` (never triggered).
  for (uint32_t i = 0; i < 1500; ++i) {
    auto body = std::make_unique<IrStmt>(IrStmt{
        .node = EventWaitIrStmt{.events = {Sensitivity{.signal = dummy, .edge = IrEdge::kPosedge}},
                                .body = std::make_unique<IrStmt>(IrStmt{.node = NopStmt{}})},
        .loc = SourceLoc::Unknown(),
    });
    d.processes.push_back(SimProcess{
        .id = ProcessId(i),
        .scope = ScopeId(0),
        .kind = SimProcessKind::kAlways,
        .body = std::move(body),
    });
  }

  // Main process: 400 iterations of `fork #1; #100; join_any; disable fork; done_cnt = done_cnt +
  // 1;`
  {
    std::vector<IrStmtPtr> branches;
    branches.push_back(std::make_unique<IrStmt>(IrStmt{
        .node = DelayIrStmt{.delay = MakeConst(1, 64),
                            .body = std::make_unique<IrStmt>(IrStmt{.node = NopStmt{}})},
        .loc = SourceLoc::Unknown(),
    }));
    branches.push_back(std::make_unique<IrStmt>(IrStmt{
        .node = DelayIrStmt{.delay = MakeConst(100, 64),
                            .body = std::make_unique<IrStmt>(IrStmt{.node = NopStmt{}})},
        .loc = SourceLoc::Unknown(),
    }));

    std::vector<IrStmtPtr> loop_body;
    loop_body.push_back(std::make_unique<IrStmt>(IrStmt{
        .node = ForkIrStmt{.join_kind = IrForkJoinKind::kJoinAny, .branches = std::move(branches)},
        .loc = SourceLoc::Unknown(),
    }));
    loop_body.push_back(std::make_unique<IrStmt>(IrStmt{
        .node = DisableForkIrStmt{},
        .loc = SourceLoc::Unknown(),
    }));
    loop_body.push_back(MakeSigAssign(
        done_cnt, 32, MakeBin(IrBinaryOp::kAdd, MakeSigRead(done_cnt), MakeConst(1, 32))));

    std::vector<IrStmtPtr> init_stmts;
    init_stmts.push_back(MakeLocalAssign(0, 32, true, MakeConst(0, 32, true)));
    std::vector<IrStmtPtr> step_stmts;
    step_stmts.push_back(MakeLocalAssign(
        0, 32, true,
        MakeBin(IrBinaryOp::kAdd, MakeLocalRead(0, 32, true), MakeConst(1, 32, true))));

    std::vector<IrStmtPtr> top_stmts;
    top_stmts.push_back(std::make_unique<IrStmt>(IrStmt{
        .node =
            ForIrStmt{
                .init = std::move(init_stmts),
                .cond =
                    MakeBin(IrBinaryOp::kLt, MakeLocalRead(0, 32, true), MakeConst(400, 32, true)),
                .step = std::move(step_stmts),
                .body = MakeBlock(std::move(loop_body)),
            },
        .loc = SourceLoc::Unknown(),
    }));
    top_stmts.push_back(std::make_unique<IrStmt>(IrStmt{
        .node = FinishIrStmt{.is_stop = false},
        .loc = SourceLoc::Unknown(),
    }));

    SimProcess proc;
    proc.id = ProcessId(1500);
    proc.scope = ScopeId(0);
    proc.kind = SimProcessKind::kInitial;
    proc.locals.push_back(
        LocalSlotMeta{.name = "i", .width = 32, .is_signed = true, .four_state = false});
    proc.body = MakeBlock(std::move(top_stmts));
    d.processes.push_back(std::move(proc));
  }

  const auto t0 = std::chrono::steady_clock::now();
  Kernel k(d);
  auto r = k.Run();
  const auto dt_us =
      std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0)
          .count();
  ASSERT_TRUE(r.has_value()) << r.error().Format();
  EXPECT_EQ(k.State().ReadEffective(done_cnt)->ToU64().value_or(0), 400u);
  std::printf("[BENCH] ForkJoinManyProcs (1500 bg + 400 fork/disable): %.2f ms\n",
              static_cast<double>(dt_us) / 1000.0);
}

#ifdef SVPP_HAS_CRAVE
ConstraintExprPtr MakeCConst(uint64_t val, uint32_t w = 32, bool sg = false) {
  return std::make_shared<ConstraintExpr>(
      ConstraintExpr{.node = CConstExpr{.value = Logic4::FromU64(w, val, sg)}});
}

ConstraintExprPtr MakeCVar(std::string name, uint32_t w = 8, bool sg = false) {
  return std::make_shared<ConstraintExpr>(
      ConstraintExpr{.node = CVarRefExpr{.name = std::move(name), .width = w, .is_signed = sg}});
}

ConstraintExprPtr MakeCBin(CBinaryOp op, ConstraintExprPtr l, ConstraintExprPtr r) {
  return std::make_shared<ConstraintExpr>(
      ConstraintExpr{.node = CBinaryExpr{.op = op, .lhs = std::move(l), .rhs = std::move(r)}});
}

ConstraintClassIR MakeBenchPacketClass() {
  ConstraintClassIR cls;
  cls.class_id = ClassId(0);
  cls.name = "BenchPacket";
  cls.fields.push_back(RandFieldDecl{.name = "addr",
                                     .field_index = 0,
                                     .width = 8,
                                     .is_signed = false,
                                     .qual = RandQualifier::kRand});
  cls.fields.push_back(RandFieldDecl{.name = "len",
                                     .field_index = 1,
                                     .width = 8,
                                     .is_signed = false,
                                     .qual = RandQualifier::kRand});
  cls.fields.push_back(RandFieldDecl{.name = "tag",
                                     .field_index = 2,
                                     .width = 8,
                                     .is_signed = false,
                                     .qual = RandQualifier::kRand});
  cls.fields.push_back(RandFieldDecl{.name = "limit",
                                     .field_index = 3,
                                     .width = 8,
                                     .is_signed = false,
                                     .qual = RandQualifier::kNone});
  cls.fields.push_back(RandFieldDecl{.name = "lanes",
                                     .field_index = 4,
                                     .width = 8,
                                     .is_signed = false,
                                     .qual = RandQualifier::kRand,
                                     .is_array = true,
                                     .is_dynamic_array = false,
                                     .fixed_array_size = 4,
                                     .elem_width = 8,
                                     .elem_signed = false});

  ConstraintBlockIR c_bounds;
  c_bounds.name = "c_bounds";
  // addr >= 8'd16 && addr < limit
  c_bounds.items.push_back(
      ConstraintItem{.node = ConstraintExprItem{
                         .expr = MakeCBin(CBinaryOp::kGe, MakeCVar("addr", 8), MakeCConst(16, 8)),
                     }});
  c_bounds.items.push_back(ConstraintItem{
      .node = ConstraintExprItem{
          .expr = MakeCBin(CBinaryOp::kLt, MakeCVar("addr", 8), MakeCVar("limit", 8)),
      }});
  // len >= 1 && len <= 16
  c_bounds.items.push_back(
      ConstraintItem{.node = ConstraintExprItem{
                         .expr = MakeCBin(CBinaryOp::kGe, MakeCVar("len", 8), MakeCConst(1, 8)),
                     }});
  c_bounds.items.push_back(
      ConstraintItem{.node = ConstraintExprItem{
                         .expr = MakeCBin(CBinaryOp::kLe, MakeCVar("len", 8), MakeCConst(16, 8)),
                     }});
  // tag == (addr ^ len)
  c_bounds.items.push_back(ConstraintItem{
      .node = ConstraintExprItem{
          .expr = MakeCBin(CBinaryOp::kEq, MakeCVar("tag", 8),
                           MakeCBin(CBinaryOp::kBitXor, MakeCVar("addr", 8), MakeCVar("len", 8))),
      }});
  // unique { lanes }
  c_bounds.items.push_back(ConstraintItem{
      .node = UniqueConstraintItem{.targets = {MakeCVar("lanes", 8)}},
  });
  // foreach (lanes[i]) lanes[i] <= 20
  {
    auto elem_ref = std::make_shared<ConstraintExpr>(ConstraintExpr{
        .node = CArrayIndexExpr{.array_name = "lanes",
                                .index = MakeCVar("i", 32, true),
                                .elem_width = 8,
                                .elem_signed = false},
    });
    ForeachConstraintItem fe;
    fe.array_name = "lanes";
    fe.iter_var = "i";
    fe.body.push_back(
        ConstraintItem{.node = ConstraintExprItem{
                           .expr = MakeCBin(CBinaryOp::kLe, std::move(elem_ref), MakeCConst(20, 8)),
                       }});
    c_bounds.items.push_back(ConstraintItem{.node = std::move(fe)});
  }
  cls.constraints.push_back(std::move(c_bounds));

  ConstraintBlockIR c_soft;
  c_soft.name = "c_soft";
  c_soft.is_soft = true;
  c_soft.items.push_back(
      ConstraintItem{.node = ConstraintExprItem{
                         .expr = MakeCBin(CBinaryOp::kLe, MakeCVar("len", 8), MakeCConst(8, 8)),
                         .is_soft = true,
                     }});
  cls.constraints.push_back(std::move(c_soft));

  return cls;
}

TEST(SvppSimCrvPerfTest, BenchCraveRepeatedRandomizeAndCacheCorrectness) {
  const ConstraintClassIR cls = MakeBenchPacketClass();
  auto solver = crave_adapter::CreateCraveSolver(
      crave_adapter::CraveOptions{.backend = crave_adapter::CraveBackend::kZ3, .seed = 1337u});
  ASSERT_TRUE(solver->RegisterClass(cls).has_value());

  // 1. Repeated randomize() microbenchmark (150 solves with invariant constraint graph).
  SolveRequest req;
  req.class_id = ClassId(0);
  req.object_id = ObjectId(1);
  req.state_values["limit"] = Logic4::FromU64(8, 0x80, false);

  const auto t0 = std::chrono::steady_clock::now();
  for (int i = 0; i < 150; ++i) {
    auto out = solver->Solve(req);
    ASSERT_TRUE(out.has_value()) << out.error().Format();
    ASSERT_TRUE(out->sat);
    const uint64_t addr = out->assignments.at("addr").ToU64().value_or(0);
    const uint64_t len = out->assignments.at("len").ToU64().value_or(0);
    const uint64_t tag = out->assignments.at("tag").ToU64().value_or(0);
    EXPECT_GE(addr, 16u);
    EXPECT_LT(addr, 0x80u);
    EXPECT_GE(len, 1u);
    EXPECT_LE(len, 8u);
    EXPECT_EQ(tag, addr ^ len);
    const auto& lanes = out->array_assignments.at("lanes");
    ASSERT_EQ(lanes.size(), 4u);
    for (size_t a = 0; a < 4; ++a) {
      EXPECT_LE(lanes[a].ToU64().value_or(99), 20u);
      for (size_t b = a + 1; b < 4; ++b) {
        EXPECT_NE(lanes[a].ToU64().value_or(0), lanes[b].ToU64().value_or(0));
      }
    }
  }
  const auto dt_us =
      std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0)
          .count();
  std::printf("[BENCH] CraveRepeatedRandomize (150 solves, Z3): %.2f ms\n",
              static_cast<double>(dt_us) / 1000.0);

  // 2. Non-rand state variable mutation (`limit` tightened to 20 -> addr MUST be in [16, 20)).
  req.state_values["limit"] = Logic4::FromU64(8, 20, false);
  for (int i = 0; i < 10; ++i) {
    auto out = solver->Solve(req);
    ASSERT_TRUE(out.has_value() && out->sat);
    const uint64_t addr = out->assignments.at("addr").ToU64().value_or(0);
    EXPECT_GE(addr, 16u);
    EXPECT_LT(addr, 20u);
  }

  // 3. `rand_mode(0)` on `addr` locks `addr` to its state value (`18`).
  req.field_rand_mode["addr"] = false;
  req.state_values["addr"] = Logic4::FromU64(8, 18, false);
  {
    auto out = solver->Solve(req);
    ASSERT_TRUE(out.has_value() && out->sat);
    EXPECT_FALSE(out->assignments.contains("addr"));
    const uint64_t len = out->assignments.at("len").ToU64().value_or(0);
    const uint64_t tag = out->assignments.at("tag").ToU64().value_or(0);
    EXPECT_EQ(tag, 18u ^ len);
  }
  req.field_rand_mode.clear();

  // 4. `constraint_mode(0)` on `c_bounds` allows `addr` outside [16, 20) and `len` unconstrained by
  // c_bounds.
  req.constraint_mode["c_bounds"] = false;
  req.state_values["limit"] =
      Logic4::FromU64(8, 10, false);  // Would be UNSAT if c_bounds were active!
  {
    auto out = solver->Solve(req);
    ASSERT_TRUE(out.has_value() && out->sat);
  }
  req.constraint_mode.clear();

  // 5. Exact seed determinism: cached solve vs fresh solver with identical per-call seed.
  req.state_values["limit"] = Logic4::FromU64(8, 0x80, false);
  req.rng_seed = 987654u;
  auto cached_out = solver->Solve(req);
  ASSERT_TRUE(cached_out.has_value() && cached_out->sat);

  auto fresh = crave_adapter::CreateCraveSolver(
      crave_adapter::CraveOptions{.backend = crave_adapter::CraveBackend::kZ3, .seed = 1337u});
  ASSERT_TRUE(fresh->RegisterClass(cls).has_value());
  auto fresh_out = fresh->Solve(req);
  ASSERT_TRUE(fresh_out.has_value() && fresh_out->sat);

  EXPECT_EQ(cached_out->assignments.at("addr"), fresh_out->assignments.at("addr"));
  EXPECT_EQ(cached_out->assignments.at("len"), fresh_out->assignments.at("len"));
  EXPECT_EQ(cached_out->assignments.at("tag"), fresh_out->assignments.at("tag"));
  EXPECT_EQ(cached_out->array_assignments.at("lanes"), fresh_out->array_assignments.at("lanes"));

  // 6. CUDD backend repeated randomize() benchmark + determinism (cached BDD samplers!).
  if (crave_adapter::IsCraveBackendAvailable(crave_adapter::CraveBackend::kCudd)) {
    auto cudd_solver = crave_adapter::CreateCraveSolver(
        crave_adapter::CraveOptions{.backend = crave_adapter::CraveBackend::kCudd, .seed = 2025u});
    ASSERT_TRUE(cudd_solver->RegisterClass(cls).has_value());
    SolveRequest creq;
    creq.class_id = ClassId(0);
    creq.object_id = ObjectId(2);
    creq.state_values["limit"] = Logic4::FromU64(8, 0x80, false);

    const auto ct0 = std::chrono::steady_clock::now();
    for (int i = 0; i < 150; ++i) {
      auto out = cudd_solver->Solve(creq);
      ASSERT_TRUE(out.has_value() && out->sat);
      const uint64_t addr = out->assignments.at("addr").ToU64().value_or(0);
      const uint64_t len = out->assignments.at("len").ToU64().value_or(0);
      const uint64_t tag = out->assignments.at("tag").ToU64().value_or(0);
      EXPECT_GE(addr, 16u);
      EXPECT_LT(addr, 0x80u);
      EXPECT_EQ(tag, addr ^ len);
    }
    const auto cdt_us = std::chrono::duration_cast<std::chrono::microseconds>(
                            std::chrono::steady_clock::now() - ct0)
                            .count();
    std::printf("[BENCH] CraveRepeatedRandomize (150 solves, CUDD): %.2f ms\n",
                static_cast<double>(cdt_us) / 1000.0);

    // Mutate state var `limit` on CUDD cached template and verify rebinding!
    creq.state_values["limit"] = Logic4::FromU64(8, 19, false);
    for (int i = 0; i < 10; ++i) {
      auto out = cudd_solver->Solve(creq);
      ASSERT_TRUE(out.has_value() && out->sat);
      const uint64_t addr = out->assignments.at("addr").ToU64().value_or(0);
      EXPECT_GE(addr, 16u);
      EXPECT_LT(addr, 19u);
    }
  }
}

TEST(SvppSimCrvPerfTest, CraveTemplateCacheRandcDistSolveBeforeAndSnapshot) {
  ConstraintClassIR cls;
  cls.class_id = ClassId(7);
  cls.name = "FullFeatures";
  cls.fields.push_back(RandFieldDecl{.name = "c",
                                     .field_index = 0,
                                     .width = 3,
                                     .is_signed = false,
                                     .qual = RandQualifier::kRandc});
  cls.fields.push_back(RandFieldDecl{.name = "mode",
                                     .field_index = 1,
                                     .width = 2,
                                     .is_signed = false,
                                     .qual = RandQualifier::kRand});
  cls.fields.push_back(RandFieldDecl{.name = "val",
                                     .field_index = 2,
                                     .width = 8,
                                     .is_signed = false,
                                     .qual = RandQualifier::kRand});
  cls.fields.push_back(RandFieldDecl{.name = "bias",
                                     .field_index = 3,
                                     .width = 8,
                                     .is_signed = false,
                                     .qual = RandQualifier::kNone});

  ConstraintBlockIR cb;
  cb.name = "c_all";
  // solve mode before val;
  cb.items.push_back(ConstraintItem{
      .node = SolveOrderItem{.before = {"mode"}, .after = {"val"}},
  });
  // mode dist { 0 := 1, 1 := 3 };
  cb.items.push_back(ConstraintItem{
      .node = DistConstraintItem{
          .target = MakeCVar("mode", 2),
          .items = {DistItemIR{.low = MakeCConst(0, 2), .weight = MakeCConst(1, 32)},
                    DistItemIR{.low = MakeCConst(1, 2), .weight = MakeCConst(3, 32)}},
      }});
  // val >= bias && val < bias + 8
  cb.items.push_back(
      ConstraintItem{.node = ConstraintExprItem{
                         .expr = MakeCBin(CBinaryOp::kGe, MakeCVar("val", 8), MakeCVar("bias", 8)),
                     }});
  cb.items.push_back(ConstraintItem{
      .node = ConstraintExprItem{
          .expr = MakeCBin(CBinaryOp::kLt, MakeCVar("val", 8),
                           MakeCBin(CBinaryOp::kAdd, MakeCVar("bias", 8), MakeCConst(8, 8))),
      }});
  cls.constraints.push_back(std::move(cb));

  auto solver = crave_adapter::CreateCraveSolver(
      crave_adapter::CraveOptions{.backend = crave_adapter::CraveBackend::kZ3, .seed = 777u});
  ASSERT_TRUE(solver->RegisterClass(cls).has_value());

  SolveRequest req;
  req.class_id = ClassId(7);
  req.object_id = ObjectId(11);
  req.state_values["bias"] = Logic4::FromU64(8, 100, false);

  // Verify full 8-value cyclic randc permutation on cached template!
  std::set<uint64_t> seen_c;
  for (int i = 0; i < 8; ++i) {
    auto out = solver->Solve(req);
    ASSERT_TRUE(out.has_value() && out->sat);
    seen_c.insert(out->assignments.at("c").ToU64().value_or(99));
    const uint64_t mode = out->assignments.at("mode").ToU64().value_or(99);
    const uint64_t val = out->assignments.at("val").ToU64().value_or(0);
    EXPECT_LE(mode, 1u);
    EXPECT_GE(val, 100u);
    EXPECT_LT(val, 108u);
  }
  EXPECT_EQ(seen_c.size(), 8u);

  // Snapshot mid-cycle, mutate state var, restore, and verify bit-exact replay across ALL fields
  // (including `solve mode before val`)!
  for (int i = 0; i < 3; ++i) {
    ASSERT_TRUE(solver->Solve(req)->sat);
  }
  auto snap = solver->CaptureSnapshot();
  ASSERT_NE(snap, nullptr);
  req.state_values["bias"] = Logic4::FromU64(8, 40, false);
  using Triple = std::tuple<uint64_t, uint64_t, uint64_t>;
  std::vector<Triple> seq1;
  for (int i = 0; i < 5; ++i) {
    auto out = solver->Solve(req);
    ASSERT_TRUE(out.has_value() && out->sat);
    const uint64_t c = out->assignments.at("c").ToU64().value_or(0);
    const uint64_t mode = out->assignments.at("mode").ToU64().value_or(0);
    const uint64_t val = out->assignments.at("val").ToU64().value_or(0);
    EXPECT_GE(val, 40u);
    EXPECT_LT(val, 48u);
    seq1.emplace_back(c, mode, val);
  }
  solver->RestoreSnapshot(snap);
  std::vector<Triple> seq2;
  for (int i = 0; i < 5; ++i) {
    auto out = solver->Solve(req);
    ASSERT_TRUE(out.has_value() && out->sat);
    seq2.emplace_back(out->assignments.at("c").ToU64().value_or(0),
                      out->assignments.at("mode").ToU64().value_or(0),
                      out->assignments.at("val").ToU64().value_or(0));
  }
  EXPECT_EQ(seq1, seq2);

  // Fresh-vs-warm seeded solve determinism for `solve mode before val`.
  {
    SolveRequest seeded = req;
    seeded.object_id = ObjectId(99);
    seeded.rng_seed = 424242u;
    auto warm_out = solver->Solve(seeded);
    ASSERT_TRUE(warm_out.has_value() && warm_out->sat);

    auto fresh_solver = crave_adapter::CreateCraveSolver(
        crave_adapter::CraveOptions{.backend = crave_adapter::CraveBackend::kZ3, .seed = 777u});
    ASSERT_TRUE(fresh_solver->RegisterClass(cls).has_value());
    auto fresh_out = fresh_solver->Solve(seeded);
    ASSERT_TRUE(fresh_out.has_value() && fresh_out->sat);
    EXPECT_EQ(warm_out->assignments.at("c"), fresh_out->assignments.at("c"));
    EXPECT_EQ(warm_out->assignments.at("mode"), fresh_out->assignments.at("mode"));
    EXPECT_EQ(warm_out->assignments.at("val"), fresh_out->assignments.at("val"));
  }

  // RegisterClass re-registration invalidates cached template cleanly.
  cls.constraints[0].items.push_back(
      ConstraintItem{.node = ConstraintExprItem{
                         .expr = MakeCBin(CBinaryOp::kEq, MakeCVar("val", 8), MakeCVar("bias", 8)),
                     }});
  ASSERT_TRUE(solver->RegisterClass(cls).has_value());
  auto out = solver->Solve(req);
  ASSERT_TRUE(out.has_value() && out->sat);
  EXPECT_EQ(out->assignments.at("val").ToU64().value_or(0), 40u);
}

TEST(SvppSimCrvPerfTest, CraveTemplateCacheExternalArrayValuesAndObjectZeroRandc) {
  // 1. External `req.array_values` referenced via `CArraySizeExpr` changing size across calls
  //    MUST NOT return stale cached values.
  {
    ConstraintClassIR cls;
    cls.class_id = ClassId(12);
    cls.name = "ExtArrClass";
    cls.fields.push_back(RandFieldDecl{.name = "x",
                                       .field_index = 0,
                                       .width = 8,
                                       .is_signed = false,
                                       .qual = RandQualifier::kRand});
    ConstraintBlockIR cb;
    cb.name = "c_ext";
    auto ext_sz = std::make_shared<ConstraintExpr>(
        ConstraintExpr{.node = CArraySizeExpr{.array_name = "ext_arr"}});
    cb.items.push_back(ConstraintItem{
        .node = ConstraintExprItem{.expr = MakeCBin(CBinaryOp::kEq, MakeCVar("x", 8), ext_sz)},
    });
    cls.constraints.push_back(std::move(cb));

    auto solver = crave_adapter::CreateCraveSolver(
        crave_adapter::CraveOptions{.backend = crave_adapter::CraveBackend::kZ3, .seed = 123u});
    ASSERT_TRUE(solver->RegisterClass(cls).has_value());

    SolveRequest req;
    req.class_id = ClassId(12);
    req.object_id = ObjectId(1);
    req.array_values["ext_arr"] = {Logic4::FromU64(8, 10, false), Logic4::FromU64(8, 20, false)};
    auto out1 = solver->Solve(req);
    ASSERT_TRUE(out1.has_value() && out1->sat);
    EXPECT_EQ(out1->assignments.at("x").ToU64().value_or(99), 2u);

    req.array_values["ext_arr"] = {Logic4::FromU64(8, 1, false), Logic4::FromU64(8, 2, false),
                                   Logic4::FromU64(8, 3, false), Logic4::FromU64(8, 4, false),
                                   Logic4::FromU64(8, 5, false)};
    auto out2 = solver->Solve(req);
    ASSERT_TRUE(out2.has_value() && out2->sat);
    EXPECT_EQ(out2->assignments.at("x").ToU64().value_or(99), 5u);
  }

  // 2. `ObjectId(0)` with `randc` must cache and invalidate cleanly on `ResetObjectState(0)`.
  {
    ConstraintClassIR cls;
    cls.class_id = ClassId(13);
    cls.name = "ObjZeroRandc";
    cls.fields.push_back(RandFieldDecl{.name = "rc",
                                       .field_index = 0,
                                       .width = 2,
                                       .is_signed = false,
                                       .qual = RandQualifier::kRandc});
    auto solver = crave_adapter::CreateCraveSolver(
        crave_adapter::CraveOptions{.backend = crave_adapter::CraveBackend::kZ3, .seed = 55u});
    ASSERT_TRUE(solver->RegisterClass(cls).has_value());

    SolveRequest req;
    req.class_id = ClassId(13);
    req.object_id = ObjectId(0);
    std::set<uint64_t> seen;
    for (int i = 0; i < 4; ++i) {
      auto out = solver->Solve(req);
      ASSERT_TRUE(out.has_value() && out->sat);
      seen.insert(out->assignments.at("rc").ToU64().value_or(99));
    }
    EXPECT_EQ(seen.size(), 4u);
    solver->ResetObjectState(ObjectId(0));
    auto out_after = solver->Solve(req);
    ASSERT_TRUE(out_after.has_value() && out_after->sat);
  }
}

TEST(SvppSimCrvPerfTest, CraveSolveOrderExprInForeachAndWholeArray) {
  auto make_idx = [](std::string arr, std::string iter, uint32_t ew) {
    return std::make_shared<ConstraintExpr>(ConstraintExpr{
        .node = CArrayIndexExpr{.array_name = std::move(arr),
                                .index = MakeCVar(std::move(iter), 32, true),
                                .elem_width = ew,
                                .elem_signed = false},
    });
  };

  // 1. `foreach (a[j]) { (a[j] == 0) -> (b[j] == 0); solve a[j] before b[j]; }`
  //    Without solve-order, P(a[j] == 0) = 1/17 (~5.9%); with solve-order, P(a[j] == 0) = 50%.
  {
    ConstraintClassIR cls;
    cls.class_id = ClassId(21);
    cls.name = "ForeachSolveOrderClass";
    cls.fields.push_back(RandFieldDecl{.name = "a",
                                       .field_index = 0,
                                       .width = 1,
                                       .is_signed = false,
                                       .qual = RandQualifier::kRand,
                                       .is_array = true,
                                       .fixed_array_size = 4,
                                       .elem_width = 1,
                                       .elem_signed = false});
    cls.fields.push_back(RandFieldDecl{.name = "b",
                                       .field_index = 1,
                                       .width = 4,
                                       .is_signed = false,
                                       .qual = RandQualifier::kRand,
                                       .is_array = true,
                                       .fixed_array_size = 4,
                                       .elem_width = 4,
                                       .elem_signed = false});

    ForeachConstraintItem fe;
    fe.array_name = "a";
    fe.iter_var = "j";
    fe.body.push_back(ConstraintItem{
        .node = ConstraintExprItem{
            .expr = MakeCBin(CBinaryOp::kImplies,
                             MakeCBin(CBinaryOp::kEq, make_idx("a", "j", 1), MakeCConst(0, 1)),
                             MakeCBin(CBinaryOp::kEq, make_idx("b", "j", 4), MakeCConst(0, 4))),
        }});
    fe.body.push_back(ConstraintItem{.node = SolveOrderItem{
                                         .before_exprs = {make_idx("a", "j", 1)},
                                         .after_exprs = {make_idx("b", "j", 4)},
                                     }});
    ConstraintBlockIR cb;
    cb.name = "c_foreach_so";
    cb.items.push_back(ConstraintItem{.node = std::move(fe)});
    cls.constraints.push_back(std::move(cb));

    auto solver = crave_adapter::CreateCraveSolver(
        crave_adapter::CraveOptions{.backend = crave_adapter::CraveBackend::kZ3, .seed = 9001u});
    ASSERT_TRUE(solver->RegisterClass(cls).has_value());

    SolveRequest req;
    req.class_id = ClassId(21);
    req.object_id = ObjectId(1);
    size_t zero_count = 0;
    constexpr size_t kTrials = 160;
    for (size_t t = 0; t < kTrials; ++t) {
      auto out = solver->Solve(req);
      ASSERT_TRUE(out.has_value() && out->sat);
      const auto& av = out->array_assignments.at("a");
      const auto& bv = out->array_assignments.at("b");
      ASSERT_EQ(av.size(), 4u);
      ASSERT_EQ(bv.size(), 4u);
      for (size_t j = 0; j < 4u; ++j) {
        const uint64_t a_val = av[j].ToU64().value_or(99);
        const uint64_t b_val = bv[j].ToU64().value_or(99);
        if (a_val == 0u) {
          EXPECT_EQ(b_val, 0u);
          ++zero_count;
        }
      }
    }
    EXPECT_GE(zero_count, 240u);
    EXPECT_LE(zero_count, 400u);

    // Seeded fresh-vs-warm determinism (verifies template cache honors expression solve_order).
    SolveRequest seeded = req;
    seeded.rng_seed = 123456u;
    auto warm_out = solver->Solve(seeded);
    ASSERT_TRUE(warm_out.has_value() && warm_out->sat);
    auto fresh_solver = crave_adapter::CreateCraveSolver(
        crave_adapter::CraveOptions{.backend = crave_adapter::CraveBackend::kZ3, .seed = 9001u});
    ASSERT_TRUE(fresh_solver->RegisterClass(cls).has_value());
    auto fresh_out = fresh_solver->Solve(seeded);
    ASSERT_TRUE(fresh_out.has_value() && fresh_out->sat);
    EXPECT_EQ(warm_out->array_assignments.at("a"), fresh_out->array_assignments.at("a"));
    EXPECT_EQ(warm_out->array_assignments.at("b"), fresh_out->array_assignments.at("b"));
  }

  // 2. Whole-array `CVarRefExpr` (wrapped in `CCastExpr`) `solve a before b;`
  {
    ConstraintClassIR cls;
    cls.class_id = ClassId(22);
    cls.name = "WholeArraySolveOrderClass";
    cls.fields.push_back(RandFieldDecl{.name = "a",
                                       .field_index = 0,
                                       .width = 1,
                                       .is_signed = false,
                                       .qual = RandQualifier::kRand,
                                       .is_array = true,
                                       .fixed_array_size = 4,
                                       .elem_width = 1,
                                       .elem_signed = false});
    cls.fields.push_back(RandFieldDecl{.name = "b",
                                       .field_index = 1,
                                       .width = 4,
                                       .is_signed = false,
                                       .qual = RandQualifier::kRand,
                                       .is_array = true,
                                       .fixed_array_size = 4,
                                       .elem_width = 4,
                                       .elem_signed = false});

    ForeachConstraintItem fe;
    fe.array_name = "a";
    fe.iter_var = "j";
    fe.body.push_back(ConstraintItem{
        .node = ConstraintExprItem{
            .expr = MakeCBin(CBinaryOp::kImplies,
                             MakeCBin(CBinaryOp::kEq, make_idx("a", "j", 1), MakeCConst(0, 1)),
                             MakeCBin(CBinaryOp::kEq, make_idx("b", "j", 4), MakeCConst(0, 4))),
        }});

    auto cast_a = std::make_shared<ConstraintExpr>(ConstraintExpr{
        .node = CCastExpr{.target_width = 0, .operand = MakeCVar("a", 1)},
    });
    ConstraintBlockIR cb;
    cb.name = "c_whole_so";
    cb.items.push_back(ConstraintItem{.node = std::move(fe)});
    cb.items.push_back(ConstraintItem{.node = SolveOrderItem{
                                          .before_exprs = {std::move(cast_a)},
                                          .after_exprs = {MakeCVar("b", 4)},
                                      }});
    cls.constraints.push_back(std::move(cb));

    auto solver = crave_adapter::CreateCraveSolver(
        crave_adapter::CraveOptions{.backend = crave_adapter::CraveBackend::kZ3, .seed = 9002u});
    ASSERT_TRUE(solver->RegisterClass(cls).has_value());

    SolveRequest req;
    req.class_id = ClassId(22);
    req.object_id = ObjectId(2);
    size_t zero_count = 0;
    for (size_t t = 0; t < 160; ++t) {
      auto out = solver->Solve(req);
      ASSERT_TRUE(out.has_value() && out->sat);
      const auto& av = out->array_assignments.at("a");
      const auto& bv = out->array_assignments.at("b");
      ASSERT_EQ(av.size(), 4u);
      ASSERT_EQ(bv.size(), 4u);
      for (size_t j = 0; j < 4u; ++j) {
        if (av[j].ToU64().value_or(99) == 0u) {
          EXPECT_EQ(bv[j].ToU64().value_or(99), 0u);
          ++zero_count;
        }
      }
    }
    EXPECT_GE(zero_count, 240u);
    EXPECT_LE(zero_count, 400u);
  }

  // 3. Phase-1 dynamic array `.size()` solve ordering: `solve x before dyn.size();`
  //    Without solve-order, P(x == 0) = 1/9 (~11%); with solve-order, P(x == 0) = 50%.
  {
    ConstraintClassIR cls;
    cls.class_id = ClassId(23);
    cls.name = "DynSizeSolveOrderClass";
    cls.fields.push_back(RandFieldDecl{.name = "x",
                                       .field_index = 0,
                                       .width = 1,
                                       .is_signed = false,
                                       .qual = RandQualifier::kRand});
    cls.fields.push_back(RandFieldDecl{.name = "dyn",
                                       .field_index = 1,
                                       .width = 8,
                                       .is_signed = false,
                                       .qual = RandQualifier::kRand,
                                       .is_array = true,
                                       .is_dynamic_array = true,
                                       .elem_width = 8,
                                       .elem_signed = false});

    auto dyn_sz = std::make_shared<ConstraintExpr>(
        ConstraintExpr{.node = CArraySizeExpr{.array_name = "dyn"}});
    ConstraintBlockIR cb;
    cb.name = "c_sz_so";
    cb.items.push_back(
        ConstraintItem{.node = ConstraintExprItem{
                           .expr = MakeCBin(CBinaryOp::kGe, dyn_sz, MakeCConst(1, 32, true)),
                       }});
    cb.items.push_back(
        ConstraintItem{.node = ConstraintExprItem{
                           .expr = MakeCBin(CBinaryOp::kLe, dyn_sz, MakeCConst(8, 32, true)),
                       }});
    cb.items.push_back(ConstraintItem{
        .node = ConstraintExprItem{
            .expr = MakeCBin(CBinaryOp::kIff,
                             MakeCBin(CBinaryOp::kEq, MakeCVar("x", 1), MakeCConst(0, 1)),
                             MakeCBin(CBinaryOp::kEq, dyn_sz, MakeCConst(1, 32, true))),
        }});
    cb.items.push_back(ConstraintItem{.node = SolveOrderItem{
                                          .before_exprs = {MakeCVar("x", 1)},
                                          .after_exprs = {dyn_sz},
                                      }});
    cls.constraints.push_back(std::move(cb));

    auto solver = crave_adapter::CreateCraveSolver(
        crave_adapter::CraveOptions{.backend = crave_adapter::CraveBackend::kZ3, .seed = 9003u});
    ASSERT_TRUE(solver->RegisterClass(cls).has_value());

    SolveRequest req;
    req.class_id = ClassId(23);
    req.object_id = ObjectId(3);
    size_t x_zero_count = 0;
    for (size_t t = 0; t < 160; ++t) {
      auto out = solver->Solve(req);
      ASSERT_TRUE(out.has_value() && out->sat);
      const uint64_t xv = out->assignments.at("x").ToU64().value_or(99);
      const size_t sz = out->array_assignments.at("dyn").size();
      EXPECT_GE(sz, 1u);
      EXPECT_LE(sz, 8u);
      EXPECT_EQ(xv == 0u, sz == 1u);
      if (xv == 0u) {
        ++x_zero_count;
      }
    }
    EXPECT_GE(x_zero_count, 55u);
    EXPECT_LE(x_zero_count, 105u);
  }

  // 4. `randc` exclusion (IEEE 1800-2023 §18.5.10) and independent `before_exprs` / legacy `after`.
  {
    ConstraintClassIR cls;
    cls.class_id = ClassId(24);
    cls.name = "RandcAndMixedSolveOrderClass";
    cls.fields.push_back(RandFieldDecl{.name = "rc",
                                       .field_index = 0,
                                       .width = 2,
                                       .is_signed = false,
                                       .qual = RandQualifier::kRandc});
    cls.fields.push_back(RandFieldDecl{.name = "a",
                                       .field_index = 1,
                                       .width = 1,
                                       .is_signed = false,
                                       .qual = RandQualifier::kRand});
    cls.fields.push_back(RandFieldDecl{.name = "b",
                                       .field_index = 2,
                                       .width = 4,
                                       .is_signed = false,
                                       .qual = RandQualifier::kRand});

    ConstraintBlockIR cb;
    cb.name = "c_randc_mixed";
    cb.items.push_back(ConstraintItem{
        .node = ConstraintExprItem{
            .expr = MakeCBin(CBinaryOp::kImplies,
                             MakeCBin(CBinaryOp::kEq, MakeCVar("a", 1), MakeCConst(0, 1)),
                             MakeCBin(CBinaryOp::kEq, MakeCVar("b", 4), MakeCConst(0, 4))),
        }});
    // `solve b before rc;` must ignore `rc` (`randc` is excluded from solve-before).
    cb.items.push_back(ConstraintItem{.node = SolveOrderItem{
                                          .before_exprs = {MakeCVar("b", 4)},
                                          .after_exprs = {MakeCVar("rc", 2)},
                                      }});
    // Mixed: expression-bearing `before_exprs` with legacy string `after`.
    cb.items.push_back(ConstraintItem{.node = SolveOrderItem{
                                          .after = {"b"},
                                          .before_exprs = {MakeCVar("a", 1)},
                                      }});
    cls.constraints.push_back(std::move(cb));

    auto solver = crave_adapter::CreateCraveSolver(
        crave_adapter::CraveOptions{.backend = crave_adapter::CraveBackend::kZ3, .seed = 9004u});
    ASSERT_TRUE(solver->RegisterClass(cls).has_value());

    SolveRequest req;
    req.class_id = ClassId(24);
    req.object_id = ObjectId(4);
    std::set<uint64_t> seen_rc;
    size_t a_zero_count = 0;
    for (size_t t = 0; t < 160; ++t) {
      auto out = solver->Solve(req);
      ASSERT_TRUE(out.has_value() && out->sat);
      if (t < 4u) {
        seen_rc.insert(out->assignments.at("rc").ToU64().value_or(99));
      }
      const uint64_t av = out->assignments.at("a").ToU64().value_or(99);
      const uint64_t bv = out->assignments.at("b").ToU64().value_or(99);
      if (av == 0u) {
        EXPECT_EQ(bv, 0u);
        ++a_zero_count;
      }
    }
    EXPECT_EQ(seen_rc.size(), 4u);
    EXPECT_GE(a_zero_count, 55u);
    EXPECT_LE(a_zero_count, 105u);
  }
}
#endif

TEST(SvppSimCrvPerfTest, StateBufferCopySignalPlanesFromReusesCapacityAndSkipsArrays) {
  StateBuffer src;
  const SignalId s0 = src.AddSignal(32, false, true, Logic4::FromU64(32, 0x11223344u, false));
  const SignalId s1 = src.AddSignal(64, false, true, Logic4::FromU64(64, 0xDEADBEEFCAFEULL, false));
  const ArrayId a0 = src.AddArray(32, 4096, false, true, Logic4::FromU64(32, 0x55AA55AAu, false));
  ASSERT_TRUE(s0.IsValid() && s1.IsValid() && a0.IsValid());

  StateBuffer dst;
  dst.CopySignalPlanesFrom(src);
  EXPECT_EQ(dst.SignalCount(), 2u);
  EXPECT_EQ(dst.ArrayCount(), 0u);  // Arrays intentionally skipped!
  EXPECT_EQ(dst.ReadEffective(s0)->ToU64().value_or(0), 0x11223344u);
  EXPECT_EQ(dst.ReadEffective(s1)->ToU64().value_or(0), 0xDEADBEEFCAFEULL);

  const uint32_t* val_ptr_before = dst.ValWords().data();
  const uint32_t* xz_ptr_before = dst.XzWords().data();

  ASSERT_TRUE(src.Deposit(s0, Logic4::FromU64(32, 0xAABBCCDDu, false)).has_value());
  ASSERT_TRUE(src.Force(s1, Logic4::FromU64(64, 0x123456789ABCDEF0ULL, false)).has_value());
  dst.CopySignalPlanesFrom(src);
  // Capacity reused (zero reallocation).
  EXPECT_EQ(dst.ValWords().data(), val_ptr_before);
  EXPECT_EQ(dst.XzWords().data(), xz_ptr_before);
  EXPECT_EQ(dst.ReadEffective(s0)->ToU64().value_or(0), 0xAABBCCDDu);
  EXPECT_EQ(dst.ReadEffective(s1)->ToU64().value_or(0), 0x123456789ABCDEF0ULL);
  EXPECT_TRUE(dst.IsForced(s1));

  // Release force and copy again -> dst clears force plane!
  ASSERT_TRUE(src.Release(s1).has_value());
  dst.CopySignalPlanesFrom(src);
  EXPECT_FALSE(dst.IsForced(s1));
  EXPECT_EQ(dst.ReadEffective(s1)->ToU64().value_or(0), 0xDEADBEEFCAFEULL);

  // CopyAllPlanesFrom preserves lazy array backing until first write, then reuses capacity.
  StateBuffer full;
  full.CopyAllPlanesFrom(src);
  EXPECT_EQ(full.ArrayCount(), 1u);
  EXPECT_TRUE(full.ArrayValWords().empty());
  EXPECT_EQ(full.ReadArrayElem(a0, 77)->ToU64().value_or(0), 0x55AA55AAu);

  ASSERT_TRUE(src.WriteArrayElem(a0, 77, Logic4::FromU64(32, 0xCAFEBABEu, false)).has_value());
  full.CopyAllPlanesFrom(src);
  EXPECT_EQ(full.ReadArrayElem(a0, 77)->ToU64().value_or(0), 0xCAFEBABEu);
  const uint32_t* arr_ptr_before = full.ArrayValWords().data();
  ASSERT_NE(arr_ptr_before, nullptr);
  ASSERT_TRUE(src.WriteArrayElem(a0, 78, Logic4::FromU64(32, 0x12345678u, false)).has_value());
  full.CopyAllPlanesFrom(src);
  EXPECT_EQ(full.ArrayValWords().data(), arr_ptr_before);
  EXPECT_EQ(full.ReadArrayElem(a0, 78)->ToU64().value_or(0), 0x12345678u);

  // Self-copy is a safe no-op (no overlapping memcpy UB under ASan/UBSan).
  full.CopySignalPlanesFrom(full);
  full.CopyAllPlanesFrom(full);
  EXPECT_EQ(full.ReadArrayElem(a0, 77)->ToU64().value_or(0), 0xCAFEBABEu);
}

TEST(SvppSimCrvPerfTest, KernelPreReservesSignalsAndLargeArraysFast) {
  SimDesign d;
  d.scopes.push_back(SimScope{.id = ScopeId(0), .name = "top", .full_path = "top"});
  d.InsertScopePath(ScopeId(0));

  for (uint32_t i = 0; i < 256u; ++i) {
    (void)AddSig(d, ScopeId(0), "sig_" + std::to_string(i), (i % 2u == 0u) ? 32u : 64u, i);
  }

  const Logic4 big_init = Logic4::FromU64(64, 0xDEAD'BEEF'CAFE'1234ULL, false);
  constexpr uint32_t kBigElems = 1'000'000u;
  d.arrays.push_back(SimArray{
      .id = ArrayId(0),
      .scope = ScopeId(0),
      .name = "big_mem",
      .full_path = "top.big_mem",
      .elem_width = 64,
      .elem_signed = false,
      .elem_four_state = true,
      .total_elems = kBigElems,
      .elem_init = big_init,
  });

  const Logic4 wide_init =
      Logic4::FromPlanes(96, false, {0x1111'0001u, 0x2222'0002u, 0x3333'0003u}, {0u, 0u, 0u});
  for (uint32_t i = 1u; i <= 2000u; ++i) {
    const bool wide = (i % 3u == 0u);
    d.arrays.push_back(SimArray{
        .id = ArrayId(i),
        .scope = ScopeId(0),
        .name = "arr_" + std::to_string(i),
        .full_path = "top.arr_" + std::to_string(i),
        .elem_width = wide ? 96u : 32u,
        .elem_signed = false,
        .elem_four_state = (i % 2u == 0u),
        .total_elems = 16u,
        .elem_init = wide ? wide_init : Logic4::FromU64(32, 0xA500'0000u + i, false),
    });
  }

  const auto t0 = std::chrono::steady_clock::now();
  Kernel kernel(d);
  const auto elapsed_ms =
      std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0)
          .count();

  EXPECT_TRUE(kernel.LayoutCertificate().valid);
  EXPECT_EQ(kernel.State().SignalCount(), 256u);
  EXPECT_EQ(kernel.State().ArrayCount(), 2001u);
  EXPECT_EQ(kernel.State().ReadArrayElem(ArrayId(0), 0u).value(), big_init);
  EXPECT_EQ(kernel.State().ReadArrayElem(ArrayId(0), kBigElems / 2u).value(), big_init);
  EXPECT_EQ(kernel.State().ReadArrayElem(ArrayId(0), kBigElems - 1u).value(), big_init);
  EXPECT_EQ(kernel.State().ReadArrayElem(ArrayId(3), 15u).value(), wide_init);
  EXPECT_EQ(kernel.State().ReadArrayElem(ArrayId(2000), 15u).value().ToU64().value_or(0),
            0xA500'0000u + 2000u);
#ifdef NDEBUG
  EXPECT_LT(elapsed_ms, 1000) << "Kernel construction with 1M-elem + 2k arrays took " << elapsed_ms
                              << " ms";
#else
  (void)elapsed_ms;
#endif
}

TEST(SvppSimCrvPerfTest, SimDesignTransparentStringViewLookups) {
  SimDesign d;
  d.scopes.push_back(SimScope{.id = ScopeId(0), .name = "top", .full_path = "top"});
  d.InsertScopePath(ScopeId(0));
  const SignalId s0 = AddSig(d, ScopeId(0), "bus_data", 32, 0);
  d.arrays.push_back(SimArray{
      .id = ArrayId(0),
      .scope = ScopeId(0),
      .name = "ram",
      .full_path = "top.ram",
      .elem_width = 32,
      .total_elems = 16,
      .elem_init = Logic4::Zero(32, false),
  });
  d.InsertArrayPath(ArrayId(0));

  const std::string buf = "prefix::top.bus_data::top.ram::top::suffix";
  EXPECT_EQ(d.FindSignal(std::string_view(buf).substr(8, 12)), s0);
  EXPECT_EQ(d.FindArray(std::string_view(buf).substr(22, 7)), ArrayId(0));
  EXPECT_EQ(d.FindScope(std::string_view(buf).substr(31, 3)), ScopeId(0));
  EXPECT_FALSE(d.FindSignal("top.missing").has_value());
  EXPECT_FALSE(d.FindArray("top.missing").has_value());
  EXPECT_FALSE(d.FindScope("top.missing").has_value());
}

TEST(SvppSimCrvPerfTest, CheckpointRoundTripWithTaskForkAndDelayedNba) {
  SimDesign d;
  d.scopes.push_back(SimScope{.id = ScopeId(0), .name = "top", .full_path = "top"});
  d.InsertScopePath(ScopeId(0));
  const SignalId val = AddSig(d, ScopeId(0), "val", 32, 0);

  // Task 0: `#5; val <= #3 (val + 10); #10; val = val + 1;`
  {
    SimSubprogram sub;
    sub.id = 0;
    sub.full_path = "top.work";
    sub.is_task = true;
    sub.owner_scope = ScopeId(0);
    auto nba = std::make_unique<IrStmt>(IrStmt{
        .node =
            AssignIrStmt{
                .non_blocking = true,
                .lhs =
                    IrLvalue{.target = SignalLval{.signal = val}, .width = 32, .is_signed = false},
                .rhs = MakeBin(IrBinaryOp::kAdd, MakeSigRead(val), MakeConst(10, 32)),
                .intra =
                    std::make_unique<AssignIntraDelay>(AssignIntraDelay{.delay = MakeConst(3, 64)}),
            },
        .loc = SourceLoc::Unknown(),
    });
    sub.body.push_back(std::make_unique<IrStmt>(IrStmt{
        .node = DelayIrStmt{.delay = MakeConst(5, 64), .body = std::move(nba)},
        .loc = SourceLoc::Unknown(),
    }));
    sub.body.push_back(std::make_unique<IrStmt>(IrStmt{
        .node =
            DelayIrStmt{
                .delay = MakeConst(10, 64),
                .body = MakeSigAssign(
                    val, 32, MakeBin(IrBinaryOp::kAdd, MakeSigRead(val), MakeConst(1, 32))),
            },
        .loc = SourceLoc::Unknown(),
    }));
    d.subprograms.push_back(std::move(sub));
  }

  // Process 0: `initial begin fork work(); join $finish; end`
  {
    std::vector<IrStmtPtr> branches;
    branches.push_back(std::make_unique<IrStmt>(IrStmt{
        .node = TaskCallIrStmt{.subprogram_id = 0},
        .loc = SourceLoc::Unknown(),
    }));
    std::vector<IrStmtPtr> stmts;
    stmts.push_back(std::make_unique<IrStmt>(IrStmt{
        .node = ForkIrStmt{.join_kind = IrForkJoinKind::kJoin, .branches = std::move(branches)},
        .loc = SourceLoc::Unknown(),
    }));
    stmts.push_back(std::make_unique<IrStmt>(IrStmt{
        .node = FinishIrStmt{.is_stop = false},
        .loc = SourceLoc::Unknown(),
    }));
    d.processes.push_back(SimProcess{
        .id = ProcessId(0),
        .scope = ScopeId(0),
        .kind = SimProcessKind::kInitial,
        .body = MakeBlock(std::move(stmts)),
    });
  }

  const auto ckpt_path = std::filesystem::temp_directory_path() / "svpp_perf_ckpt_roundtrip.ckpt";
  std::error_code ec;
  std::filesystem::remove(ckpt_path, ec);

  // Run until t=6 (inside task after scheduling delayed NBA for t=8, blocked on #10 until t=15).
  {
    Kernel k1(d);
    auto r1 = k1.RunUntil(6);
    ASSERT_TRUE(r1.has_value()) << r1.error().Format();
    ASSERT_TRUE(k1.SaveCheckpoint(ckpt_path).has_value());
  }

  // Restore in fresh Kernel and finish -> delayed NBA (+10 at t=8) and final assign (+1 at t=15)
  // must both execute and wake the parent `fork..join` cleanly!
  {
    Kernel k2(d);
    auto load_st = k2.LoadCheckpoint(ckpt_path);
    ASSERT_TRUE(load_st.has_value()) << load_st.error().Format();
    auto r2 = k2.Run();
    ASSERT_TRUE(r2.has_value()) << r2.error().Format();
    EXPECT_EQ(k2.State().ReadEffective(val)->ToU64().value_or(0), 11u);
    EXPECT_EQ(r2->end_time, 15u);
  }
  std::filesystem::remove(ckpt_path, ec);
}

TEST(SvppSimCrvPerfTest, AutoGcSafePointsDoNotCollectMidExprHandles) {
  SimDesign d;
  d.scopes.push_back(SimScope{.id = ScopeId(0), .name = "top", .full_path = "top"});
  d.InsertScopePath(ScopeId(0));
  const SignalId out_sum = AddSig(d, ScopeId(0), "out_sum", 32, 0);

  // Class 0: `Bar { int val = 42; }`
  {
    SimClassDef bar;
    bar.id = ClassId(0);
    bar.name = "Bar";
    bar.fields.push_back(ClassFieldMeta{
        .name = "val",
        .field_index = 0,
        .width = 32,
        .is_signed = true,
        .four_state = false,
        .init_val = Logic4::FromU64(32, 42, true),
    });
    bar.field_index.emplace("val", 0);
    d.classes.push_back(std::move(bar));
    d.class_by_name.emplace("Bar", ClassId(0));
  }

  // Class 1: `Outer { Bar b1 = new(); Bar b2 = new(); }`
  {
    SimClassDef outer;
    outer.id = ClassId(1);
    outer.name = "Outer";
    outer.fields.push_back(ClassFieldMeta{
        .name = "b1",
        .field_index = 0,
        .width = 64,
        .is_signed = false,
        .four_state = false,
        .hvl_kind = HvlKind::kClassObject,
        .class_id = ClassId(0),
        .init_val = Logic4::Zero(64, false),
        .init_new = true,
    });
    outer.fields.push_back(ClassFieldMeta{
        .name = "b2",
        .field_index = 1,
        .width = 64,
        .is_signed = false,
        .four_state = false,
        .hvl_kind = HvlKind::kClassObject,
        .class_id = ClassId(0),
        .init_val = Logic4::Zero(64, false),
        .init_new = true,
    });
    outer.field_index.emplace("b1", 0);
    outer.field_index.emplace("b2", 1);
    d.classes.push_back(std::move(outer));
    d.class_by_name.emplace("Outer", ClassId(1));
  }

  auto make_field_read = [](IrExprPtr obj, std::string field) {
    return std::make_unique<IrExpr>(IrExpr{
        .node = ObjFieldReadIrExpr{.obj_expr = std::move(obj), .field_name = std::move(field)},
        .loc = SourceLoc::Unknown(),
    });
  };
  auto make_new_obj = [](ClassId cid) {
    return std::make_unique<IrExpr>(IrExpr{
        .node = std::make_unique<HvlNewIrExpr>(
            HvlNewIrExpr{.kind = HvlKind::kClassObject, .class_id = cid}),
        .loc = SourceLoc::Unknown(),
    });
  };

  // Task 0: `take_two(Outer a, Outer b)` -> `out_sum = a.b1.val + a.b2.val + b.b1.val + b.b2.val`
  {
    SimSubprogram sub;
    sub.id = 0;
    sub.full_path = "top.take_two";
    sub.is_task = true;
    sub.is_automatic = true;
    sub.owner_scope = ScopeId(0);
    sub.locals.push_back(LocalSlotMeta{.name = "a",
                                       .width = 64,
                                       .is_signed = false,
                                       .hvl_kind = HvlKind::kClassObject,
                                       .class_id = ClassId(1)});
    sub.locals.push_back(LocalSlotMeta{.name = "b",
                                       .width = 64,
                                       .is_signed = false,
                                       .hvl_kind = HvlKind::kClassObject,
                                       .class_id = ClassId(1)});
    sub.args.push_back(SubprogramArgMeta{
        .name = "a", .dir = ArgDir::kInput, .local_slot = 0, .width = 64, .is_signed = false});
    sub.args.push_back(SubprogramArgMeta{
        .name = "b", .dir = ArgDir::kInput, .local_slot = 1, .width = 64, .is_signed = false});

    auto sum_a =
        MakeBin(IrBinaryOp::kAdd,
                make_field_read(make_field_read(MakeLocalRead(0, 64, false), "b1"), "val"),
                make_field_read(make_field_read(MakeLocalRead(0, 64, false), "b2"), "val"));
    auto sum_b =
        MakeBin(IrBinaryOp::kAdd,
                make_field_read(make_field_read(MakeLocalRead(1, 64, false), "b1"), "val"),
                make_field_read(make_field_read(MakeLocalRead(1, 64, false), "b2"), "val"));
    sub.body.push_back(
        MakeSigAssign(out_sum, 32, MakeBin(IrBinaryOp::kAdd, std::move(sum_a), std::move(sum_b))));
    d.subprograms.push_back(std::move(sub));
  }

  // Initial: `take_two(new Outer(), new Outer()); for (i = 0; i < 16; ++i) tmp = new Bar();
  // $finish;`
  {
    std::vector<IrStmtPtr> stmts;
    std::vector<IrExprPtr> call_args;
    call_args.push_back(make_new_obj(ClassId(1)));
    call_args.push_back(make_new_obj(ClassId(1)));
    stmts.push_back(std::make_unique<IrStmt>(IrStmt{
        .node = TaskCallIrStmt{.subprogram_id = 0, .args = std::move(call_args)},
        .loc = SourceLoc::Unknown(),
    }));

    std::vector<IrStmtPtr> init_s;
    init_s.push_back(MakeLocalAssign(0, 32, true, MakeConst(0, 32, true)));
    std::vector<IrStmtPtr> step_s;
    step_s.push_back(MakeLocalAssign(
        0, 32, true,
        MakeBin(IrBinaryOp::kAdd, MakeLocalRead(0, 32, true), MakeConst(1, 32, true))));
    stmts.push_back(std::make_unique<IrStmt>(IrStmt{
        .node =
            ForIrStmt{
                .init = std::move(init_s),
                .cond =
                    MakeBin(IrBinaryOp::kLt, MakeLocalRead(0, 32, true), MakeConst(16, 32, true)),
                .step = std::move(step_s),
                .body = MakeLocalAssign(1, 64, false, make_new_obj(ClassId(0))),
            },
        .loc = SourceLoc::Unknown(),
    }));
    stmts.push_back(std::make_unique<IrStmt>(IrStmt{
        .node = FinishIrStmt{.is_stop = false},
        .loc = SourceLoc::Unknown(),
    }));

    SimProcess p;
    p.id = ProcessId(0);
    p.scope = ScopeId(0);
    p.kind = SimProcessKind::kInitial;
    p.locals.push_back(LocalSlotMeta{.name = "i", .width = 32, .is_signed = true});
    p.locals.push_back(LocalSlotMeta{.name = "tmp",
                                     .width = 64,
                                     .is_signed = false,
                                     .hvl_kind = HvlKind::kClassObject,
                                     .class_id = ClassId(0)});
    p.body = MakeBlock(std::move(stmts));
    d.processes.push_back(std::move(p));
  }

  RunOptions opts;
  opts.enable_hvl_gc = true;
  opts.hvl_gc_threshold = 1;
  Kernel k(d, opts);
  auto r = k.Run();
  ASSERT_TRUE(r.has_value()) << r.error().Format();
  // Both `new Outer()` args and their nested `b1`/`b2` survived arg evaluation & field init!
  EXPECT_EQ(k.State().ReadEffective(out_sum)->ToU64().value_or(0), 168u);
  // Loop-header safe points collected transient `Bar` objects without UAF.
  EXPECT_GT(k.GcStats().collections, 0u);
  EXPECT_GT(k.GcStats().reclaimed_objects, 0u);
}

TEST(SvppSimCrvPerfTest, PreponedScanDetectsSampledInAssignLhsAndArrayStream) {
  // Case A: `$sampled(sig)` appears ONLY inside `AssignIrStmt::lhs` (`ArrayLval::indices`),
  // with NO concurrent assertions, NO clockings, and NO `$sampled` in any RHS.
  {
    SimDesign d;
    d.scopes.push_back(SimScope{.id = ScopeId(0), .name = "top", .full_path = "top"});
    d.InsertScopePath(ScopeId(0));
    const SignalId sig = AddSig(d, ScopeId(0), "sig", 32, 1);

    d.arrays.push_back(SimArray{
        .id = ArrayId(0),
        .scope = ScopeId(0),
        .name = "mem",
        .full_path = "top.mem",
        .elem_width = 32,
        .elem_signed = false,
        .elem_four_state = true,
        .dims = {ArrayDimInfo{.left = 0, .right = 3, .count = 4}},
        .total_elems = 4,
        .elem_init = Logic4::FromU64(32, 10, false),
    });
    d.InsertArrayPath(ArrayId(0));

    std::vector<IrStmtPtr> body;
    body.push_back(MakeSigAssign(sig, 32, MakeConst(2, 32)));
    {
      std::vector<IrExprPtr> sampled_args;
      sampled_args.push_back(MakeSigRead(sig));
      auto sampled_sig = std::make_unique<IrExpr>(IrExpr{
          .node = SysFuncIrExpr{.kind = SysFuncKind::kSampled, .args = std::move(sampled_args)},
          .loc = SourceLoc::Unknown(),
      });
      std::vector<IrExprPtr> lhs_idx;
      lhs_idx.push_back(std::move(sampled_sig));
      body.push_back(std::make_unique<IrStmt>(IrStmt{
          .node =
              AssignIrStmt{
                  .non_blocking = false,
                  .lhs =
                      IrLvalue{
                          .target = std::make_unique<ArrayLval>(
                              ArrayLval{.array = ArrayId(0), .indices = std::move(lhs_idx)}),
                          .width = 32,
                          .is_signed = false,
                      },
                  .rhs = MakeConst(77, 32),
              },
          .loc = SourceLoc::Unknown(),
      }));
    }

    std::vector<IrStmtPtr> top;
    top.push_back(std::make_unique<IrStmt>(IrStmt{
        .node = DelayIrStmt{.delay = MakeConst(5, 64), .body = MakeBlock(std::move(body))},
        .loc = SourceLoc::Unknown(),
    }));
    top.push_back(std::make_unique<IrStmt>(IrStmt{
        .node = FinishIrStmt{.is_stop = false},
        .loc = SourceLoc::Unknown(),
    }));
    d.processes.push_back(SimProcess{
        .id = ProcessId(0),
        .scope = ScopeId(0),
        .kind = SimProcessKind::kInitial,
        .body = MakeBlock(std::move(top)),
    });

    Kernel k(d);
    auto r = k.Run();
    ASSERT_TRUE(r.has_value()) << r.error().Format();
    // Preponed `sig` was 1 (not mutated 2), so `mem[1]` gets 77 and `mem[2]` stays 10!
    EXPECT_EQ(k.State().ReadArrayElem(ArrayId(0), 1)->ToU64().value_or(0), 77u);
    EXPECT_EQ(k.State().ReadArrayElem(ArrayId(0), 2)->ToU64().value_or(0), 10u);
  }

  // Case B: Fixed array read via `$sampled({>>{mem}})` (`StreamIrExpr` with `fixed_array`,
  // NO `ArrayReadExpr`) must trigger `needs_preponed_arrays = true`.
  {
    SimDesign d;
    d.scopes.push_back(SimScope{.id = ScopeId(0), .name = "top", .full_path = "top"});
    d.InsertScopePath(ScopeId(0));
    const SignalId packed_obs = AddSig(d, ScopeId(0), "packed_obs", 16, 0);

    d.arrays.push_back(SimArray{
        .id = ArrayId(0),
        .scope = ScopeId(0),
        .name = "bytes",
        .full_path = "top.bytes",
        .elem_width = 8,
        .elem_signed = false,
        .elem_four_state = true,
        .dims = {ArrayDimInfo{.left = 0, .right = 1, .count = 2}},
        .total_elems = 2,
        .elem_init = Logic4::FromU64(8, 0x12, false),
    });
    d.InsertArrayPath(ArrayId(0));

    std::vector<IrStmtPtr> body;
    // Mutate `bytes[0] = 0xFF` in Active at t=5.
    {
      std::vector<IrExprPtr> idx0;
      idx0.push_back(MakeConst(0, 32));
      body.push_back(std::make_unique<IrStmt>(IrStmt{
          .node =
              AssignIrStmt{
                  .non_blocking = false,
                  .lhs =
                      IrLvalue{
                          .target = std::make_unique<ArrayLval>(
                              ArrayLval{.array = ArrayId(0), .indices = std::move(idx0)}),
                          .width = 8,
                          .is_signed = false,
                      },
                  .rhs = MakeConst(0xFF, 8),
              },
          .loc = SourceLoc::Unknown(),
      }));
    }
    // Sample `{>>{bytes}}` via `$sampled(...)` -> must observe preponed `0x1212`, NOT `0xFF12`!
    {
      std::vector<StreamIrItem> sitems;
      sitems.push_back(StreamIrItem{
          .expr = nullptr,
          .fixed_array = ArrayId(0),
          .elem_width = 8,
      });
      auto stream_expr = std::make_unique<IrExpr>(IrExpr{
          .node = StreamIrExpr{.is_left = false, .slice_size = 1, .items = std::move(sitems)},
          .loc = SourceLoc::Unknown(),
      });
      std::vector<IrExprPtr> sargs;
      sargs.push_back(std::move(stream_expr));
      auto sampled_stream = std::make_unique<IrExpr>(IrExpr{
          .node = SysFuncIrExpr{.kind = SysFuncKind::kSampled, .args = std::move(sargs)},
          .loc = SourceLoc::Unknown(),
      });
      body.push_back(MakeSigAssign(packed_obs, 16, std::move(sampled_stream)));
    }

    std::vector<IrStmtPtr> top;
    top.push_back(std::make_unique<IrStmt>(IrStmt{
        .node = DelayIrStmt{.delay = MakeConst(5, 64), .body = MakeBlock(std::move(body))},
        .loc = SourceLoc::Unknown(),
    }));
    top.push_back(std::make_unique<IrStmt>(IrStmt{
        .node = FinishIrStmt{.is_stop = false},
        .loc = SourceLoc::Unknown(),
    }));
    d.processes.push_back(SimProcess{
        .id = ProcessId(0),
        .scope = ScopeId(0),
        .kind = SimProcessKind::kInitial,
        .body = MakeBlock(std::move(top)),
    });

    Kernel k(d);
    auto r = k.Run();
    ASSERT_TRUE(r.has_value()) << r.error().Format();
    EXPECT_EQ(k.State().ReadEffective(packed_obs)->ToU64().value_or(0), 0x1212u);
  }

  // Case C: `$sampled(ref_arr[0])` inside a `ref`-array subprogram (`HvlIndexReadIrExpr`
  // with `kFixedArrayRef`) must set `needs_preponed_arrays = true` and return the preponed element.
  {
    SimDesign d;
    d.scopes.push_back(SimScope{.id = ScopeId(0), .name = "top", .full_path = "top"});
    d.InsertScopePath(ScopeId(0));
    const SignalId out_obs = AddSig(d, ScopeId(0), "out_obs", 8, 0);

    d.arrays.push_back(SimArray{
        .id = ArrayId(0),
        .scope = ScopeId(0),
        .name = "arr",
        .full_path = "top.arr",
        .elem_width = 8,
        .elem_signed = false,
        .elem_four_state = true,
        .dims = {ArrayDimInfo{.left = 0, .right = 1, .count = 2}},
        .total_elems = 2,
        .elem_init = Logic4::FromU64(8, 0x34, false),
    });
    d.InsertArrayPath(ArrayId(0));

    // Subprogram 0: `task read_ref(ref logic [7:0] a[2]); out_obs = $sampled(a[0]); endtask`
    {
      SimSubprogram sub;
      sub.id = 0;
      sub.full_path = "top.read_ref";
      sub.is_task = true;
      sub.returns_void = true;
      sub.owner_scope = ScopeId(0);
      sub.args.push_back(SubprogramArgMeta{
          .name = "a",
          .dir = ArgDir::kRef,
          .local_slot = 0,
          .width = 64,
      });
      sub.locals.push_back(LocalSlotMeta{
          .name = "a",
          .width = 64,
          .hvl_kind = HvlKind::kFixedArrayRef,
          .hvl_elem_width = 8,
      });

      auto ref_read = std::make_unique<IrExpr>(IrExpr{
          .node =
              HvlIndexReadIrExpr{
                  .local_slot = 0u,
                  .kind = HvlKind::kFixedArrayRef,
                  .key_expr = MakeConst(0, 32),
              },
          .loc = SourceLoc::Unknown(),
      });
      std::vector<IrExprPtr> sargs;
      sargs.push_back(std::move(ref_read));
      auto sampled = std::make_unique<IrExpr>(IrExpr{
          .node = SysFuncIrExpr{.kind = SysFuncKind::kSampled, .args = std::move(sargs)},
          .loc = SourceLoc::Unknown(),
      });
      sub.body.push_back(MakeSigAssign(out_obs, 8, std::move(sampled)));
      d.subprograms.push_back(std::move(sub));
    }

    // Process 0: `#5; arr[0] = 8'hAA; read_ref(arr); $finish;`
    {
      std::vector<IrStmtPtr> body;
      std::vector<IrExprPtr> idx0;
      idx0.push_back(MakeConst(0, 32));
      body.push_back(std::make_unique<IrStmt>(IrStmt{
          .node =
              AssignIrStmt{
                  .non_blocking = false,
                  .lhs =
                      IrLvalue{
                          .target = std::make_unique<ArrayLval>(
                              ArrayLval{.array = ArrayId(0), .indices = std::move(idx0)}),
                          .width = 8,
                          .is_signed = false,
                      },
                  .rhs = MakeConst(0xAA, 8),
              },
          .loc = SourceLoc::Unknown(),
      }));
      std::vector<IrExprPtr> call_args;
      call_args.push_back(MakeConst(0, 64));
      std::vector<std::optional<IrLvalue>> call_lvals;
      call_lvals.push_back(IrLvalue{
          .target = ArrayRefLval{.array = ArrayId(0)},
          .width = 64,
          .is_signed = false,
      });
      body.push_back(std::make_unique<IrStmt>(IrStmt{
          .node = TaskCallIrStmt{.subprogram_id = 0,
                                 .args = std::move(call_args),
                                 .arg_lvals = std::move(call_lvals)},
          .loc = SourceLoc::Unknown(),
      }));

      std::vector<IrStmtPtr> top;
      top.push_back(std::make_unique<IrStmt>(IrStmt{
          .node = DelayIrStmt{.delay = MakeConst(5, 64), .body = MakeBlock(std::move(body))},
          .loc = SourceLoc::Unknown(),
      }));
      top.push_back(std::make_unique<IrStmt>(IrStmt{
          .node = FinishIrStmt{.is_stop = false},
          .loc = SourceLoc::Unknown(),
      }));
      d.processes.push_back(SimProcess{
          .id = ProcessId(0),
          .scope = ScopeId(0),
          .kind = SimProcessKind::kInitial,
          .body = MakeBlock(std::move(top)),
      });
    }

    Kernel k(d);
    auto r = k.Run();
    ASSERT_TRUE(r.has_value()) << r.error().Format();
    EXPECT_EQ(k.State().ReadEffective(out_obs)->ToU64().value_or(0), 0x34u);
  }
}

TEST(SvppSimCrvPerfTest, CollectionLitDynArrayToQueueAndFixedArrayBoundsPreservation) {
  SimDesign d;
  d.scopes.push_back(SimScope{.id = ScopeId(0), .name = "top", .full_path = "top"});
  d.InsertScopePath(ScopeId(0));

  // Output observation signals.
  const SignalId out_qloc_sz = AddSig(d, ScopeId(0), "out_qloc_sz", 32, 0);
  const SignalId out_qloc_0 = AddSig(d, ScopeId(0), "out_qloc_0", 32, 0);
  const SignalId out_qloc_3 = AddSig(d, ScopeId(0), "out_qloc_3", 32, 0);
  const SignalId out_qfld_sz = AddSig(d, ScopeId(0), "out_qfld_sz", 32, 0);
  const SignalId out_qfld_1 = AddSig(d, ScopeId(0), "out_qfld_1", 32, 0);
  const SignalId out_afld_4 = AddSig(d, ScopeId(0), "out_afld_4", 32, 0);
  const SignalId out_afld_1 = AddSig(d, ScopeId(0), "out_afld_1", 32, 0);
  const SignalId out_afld_0 = AddSig(d, ScopeId(0), "out_afld_0", 32, 99);
  const SignalId out_aloc_4 = AddSig(d, ScopeId(0), "out_aloc_4", 32, 0);
  const SignalId out_aloc_1 = AddSig(d, ScopeId(0), "out_aloc_1", 32, 0);
  const SignalId out_asig_4 = AddSig(d, ScopeId(0), "out_asig_4", 32, 0);
  const SignalId out_asig_1 = AddSig(d, ScopeId(0), "out_asig_1", 32, 0);
  const SignalId out_qref_sz = AddSig(d, ScopeId(0), "out_qref_sz", 32, 0);
  const SignalId out_qref_2 = AddSig(d, ScopeId(0), "out_qref_2", 32, 0);
  const SignalId out_meth_4 = AddSig(d, ScopeId(0), "out_meth_4", 32, 0);
  const SignalId out_meth_1 = AddSig(d, ScopeId(0), "out_meth_1", 32, 0);
  const SignalId out_qnba_sz = AddSig(d, ScopeId(0), "out_qnba_sz", 32, 0);
  const SignalId out_qnba_3 = AddSig(d, ScopeId(0), "out_qnba_3", 32, 0);

  // Signal fixed descending array: `int unsigned arr_sig [4:1];`
  const SignalId arr_sig(static_cast<uint32_t>(d.signals.size()));
  d.signals.push_back(SimSignal{
      .id = arr_sig,
      .scope = ScopeId(0),
      .name = "arr_sig",
      .full_path = "top.arr_sig",
      .width = 64,
      .is_signed = false,
      .four_state = false,
      .hvl_kind = HvlKind::kDynArray,
      .hvl_elem_width = 32,
      .hvl_elem_signed = false,
      .fixed_array_size = 4,
      .fixed_array_lo = 1,
      .fixed_array_descending = true,
      .init_val = Logic4::Zero(64, false),
  });
  d.InsertSignalPath(arr_sig);

  // Signal queues for `ref int unsigned q[$]` and NBA `q_nba_sig <= '{...}` tests.
  const SignalId q_ref_sig(static_cast<uint32_t>(d.signals.size()));
  d.signals.push_back(SimSignal{
      .id = q_ref_sig,
      .scope = ScopeId(0),
      .name = "q_ref_sig",
      .full_path = "top.q_ref_sig",
      .width = 64,
      .is_signed = false,
      .four_state = false,
      .hvl_kind = HvlKind::kQueue,
      .hvl_elem_width = 32,
      .hvl_elem_signed = false,
      .init_val = Logic4::Zero(64, false),
  });
  d.InsertSignalPath(q_ref_sig);

  const SignalId q_nba_sig(static_cast<uint32_t>(d.signals.size()));
  d.signals.push_back(SimSignal{
      .id = q_nba_sig,
      .scope = ScopeId(0),
      .name = "q_nba_sig",
      .full_path = "top.q_nba_sig",
      .width = 64,
      .is_signed = false,
      .four_state = false,
      .hvl_kind = HvlKind::kQueue,
      .hvl_elem_width = 32,
      .hvl_elem_signed = false,
      .init_val = Logic4::Zero(64, false),
  });
  d.InsertSignalPath(q_nba_sig);

  // Class with `int unsigned q_field[$]`, `int unsigned arr_field[4:1]`, and `task check_arr`.
  SimClassDef cdef;
  cdef.id = ClassId(0);
  cdef.name = "Holder";
  cdef.fields.push_back(ClassFieldMeta{
      .name = "q_field",
      .field_index = 0,
      .width = 64,
      .is_signed = false,
      .hvl_kind = HvlKind::kQueue,
      .elem_width = 32,
      .elem_signed = false,
  });
  cdef.field_index.emplace("q_field", 0u);
  cdef.fields.push_back(ClassFieldMeta{
      .name = "arr_field",
      .field_index = 1,
      .width = 64,
      .is_signed = false,
      .hvl_kind = HvlKind::kDynArray,
      .is_array = true,
      .fixed_array_size = 4,
      .fixed_array_lo = 1,
      .fixed_array_descending = true,
      .elem_width = 32,
      .elem_signed = false,
  });
  cdef.field_index.emplace("arr_field", 1u);
  cdef.vtable.emplace("check_arr", 1u);
  d.classes.push_back(std::move(cdef));

  auto make_dyn_lit = []() -> IrExprPtr {
    std::vector<IrExprPtr> elems;
    elems.push_back(MakeConst(10, 32));
    elems.push_back(MakeConst(20, 32));
    elems.push_back(MakeConst(30, 32));
    elems.push_back(MakeConst(40, 32));
    return std::make_unique<IrExpr>(IrExpr{
        .node =
            std::make_unique<CollectionLitIrExpr>(CollectionLitIrExpr{.kind = HvlKind::kDynArray,
                                                                      .elem_width = 32,
                                                                      .elem_signed = false,
                                                                      .elems = std::move(elems)}),
        .loc = SourceLoc::Unknown(),
    });
  };

  // Subprogram 0: `task fill_q(ref int unsigned q[$]); q = '{10, 20, 30, 40}; endtask`
  {
    SimSubprogram sub;
    sub.id = 0;
    sub.full_path = "top.fill_q";
    sub.is_task = true;
    sub.returns_void = true;
    sub.owner_scope = ScopeId(0);
    sub.args.push_back(SubprogramArgMeta{
        .name = "q",
        .dir = ArgDir::kRef,
        .local_slot = 0,
        .width = 64,
    });
    sub.locals.push_back(LocalSlotMeta{
        .name = "q",
        .width = 64,
        .is_signed = false,
        .hvl_kind = HvlKind::kQueue,
        .hvl_elem_width = 32,
        .hvl_elem_signed = false,
    });
    sub.body.push_back(std::make_unique<IrStmt>(IrStmt{
        .node = AssignIrStmt{.non_blocking = false,
                             .lhs = IrLvalue{.target = LocalLval{.slot = 0, .width = 64},
                                             .width = 64,
                                             .hvl_kind = HvlKind::kQueue},
                             .rhs = make_dyn_lit()},
        .loc = SourceLoc::Unknown(),
    }));
    d.subprograms.push_back(std::move(sub));
  }

  // Subprogram 1: `task Holder::check_arr(input int unsigned a[4:1]); out_meth_4 = a[4]; ...`
  {
    SimSubprogram sub;
    sub.id = 1;
    sub.full_path = "Holder::check_arr";
    sub.is_task = true;
    sub.returns_void = true;
    sub.owner_scope = ScopeId(0);
    sub.args.push_back(SubprogramArgMeta{
        .name = "a",
        .dir = ArgDir::kInput,
        .local_slot = 0,
        .width = 64,
    });
    sub.locals.push_back(LocalSlotMeta{
        .name = "a",
        .width = 64,
        .is_signed = false,
        .hvl_kind = HvlKind::kDynArray,
        .hvl_elem_width = 32,
        .hvl_elem_signed = false,
        .fixed_array_size = 4,
        .fixed_array_lo = 1,
        .fixed_array_descending = true,
    });
    sub.body.push_back(MakeSigAssign(out_meth_4, 32,
                                     std::make_unique<IrExpr>(IrExpr{
                                         .node = HvlIndexReadIrExpr{.local_slot = 0u,
                                                                    .kind = HvlKind::kDynArray,
                                                                    .key_expr = MakeConst(4, 32)},
                                         .loc = SourceLoc::Unknown(),
                                     })));
    sub.body.push_back(MakeSigAssign(out_meth_1, 32,
                                     std::make_unique<IrExpr>(IrExpr{
                                         .node = HvlIndexReadIrExpr{.local_slot = 0u,
                                                                    .kind = HvlKind::kDynArray,
                                                                    .key_expr = MakeConst(1, 32)},
                                         .loc = SourceLoc::Unknown(),
                                     })));
    d.subprograms.push_back(std::move(sub));
  }
  auto make_field_read = [](uint32_t obj_slot, std::string fname) -> IrExprPtr {
    return std::make_unique<IrExpr>(IrExpr{
        .node = ObjFieldReadIrExpr{.obj_expr = MakeLocalRead(obj_slot, 64, false),
                                   .field_name = std::move(fname)},
        .loc = SourceLoc::Unknown(),
    });
  };
  auto make_size_call = [](IrExprPtr recv) -> IrExprPtr {
    return std::make_unique<IrExpr>(IrExpr{
        .node = HvlMethodCallIrExpr{.receiver = std::move(recv), .method = "size"},
        .loc = SourceLoc::Unknown(),
    });
  };

  // Process locals: 0 = obj (kClassObject), 1 = q_loc (kQueue), 2 = arr_loc (kDynArray [4:1]).
  std::vector<LocalSlotMeta> proc_locals;
  proc_locals.push_back(LocalSlotMeta{
      .name = "obj",
      .width = 64,
      .is_signed = false,
      .hvl_kind = HvlKind::kClassObject,
      .class_id = ClassId(0),
      .init_val = Logic4::Zero(64, false),
  });
  proc_locals.push_back(LocalSlotMeta{
      .name = "q_loc",
      .width = 64,
      .is_signed = false,
      .hvl_kind = HvlKind::kQueue,
      .hvl_elem_width = 32,
      .hvl_elem_signed = false,
      .init_val = Logic4::Zero(64, false),
  });
  proc_locals.push_back(LocalSlotMeta{
      .name = "arr_loc",
      .width = 64,
      .is_signed = false,
      .hvl_kind = HvlKind::kDynArray,
      .hvl_elem_width = 32,
      .hvl_elem_signed = false,
      .fixed_array_size = 4,
      .fixed_array_lo = 1,
      .fixed_array_descending = true,
      .init_val = Logic4::Zero(64, false),
  });

  std::vector<IrStmtPtr> stmts;
  // obj = new();
  stmts.push_back(MakeLocalAssign(0, 64, false,
                                  std::make_unique<IrExpr>(IrExpr{
                                      .node = std::make_unique<HvlNewIrExpr>(HvlNewIrExpr{
                                          .kind = HvlKind::kClassObject, .class_id = ClassId(0)}),
                                      .loc = SourceLoc::Unknown(),
                                  })));
  // q_loc = '{10, 20, 30, 40}; (CollectionLitIrExpr{kDynArray} -> kQueue local)
  stmts.push_back(std::make_unique<IrStmt>(IrStmt{
      .node = AssignIrStmt{.non_blocking = false,
                           .lhs = IrLvalue{.target = LocalLval{.slot = 1, .width = 64},
                                           .width = 64,
                                           .hvl_kind = HvlKind::kQueue},
                           .rhs = make_dyn_lit()},
      .loc = SourceLoc::Unknown(),
  }));
  // obj.q_field = '{10, 20, 30, 40}; (CollectionLitIrExpr{kDynArray} -> kQueue field)
  stmts.push_back(std::make_unique<IrStmt>(IrStmt{
      .node = AssignIrStmt{.non_blocking = false,
                           .lhs = IrLvalue{.target = std::make_unique<ObjFieldLval>(
                                               ObjFieldLval{.obj_expr = MakeLocalRead(0, 64, false),
                                                            .field_name = "q_field"}),
                                           .width = 64,
                                           .hvl_kind = HvlKind::kQueue},
                           .rhs = make_dyn_lit()},
      .loc = SourceLoc::Unknown(),
  }));
  // obj.arr_field = '{10, 20, 30, 40}; (descending [4:1] class field)
  stmts.push_back(std::make_unique<IrStmt>(IrStmt{
      .node = AssignIrStmt{.non_blocking = false,
                           .lhs = IrLvalue{.target = std::make_unique<ObjFieldLval>(
                                               ObjFieldLval{.obj_expr = MakeLocalRead(0, 64, false),
                                                            .field_name = "arr_field"}),
                                           .width = 64,
                                           .hvl_kind = HvlKind::kDynArray},
                           .rhs = make_dyn_lit()},
      .loc = SourceLoc::Unknown(),
  }));
  // arr_loc = '{10, 20, 30, 40}; (descending [4:1] local)
  stmts.push_back(std::make_unique<IrStmt>(IrStmt{
      .node = AssignIrStmt{.non_blocking = false,
                           .lhs = IrLvalue{.target = LocalLval{.slot = 2, .width = 64},
                                           .width = 64,
                                           .hvl_kind = HvlKind::kDynArray},
                           .rhs = make_dyn_lit()},
      .loc = SourceLoc::Unknown(),
  }));
  // arr_sig = '{10, 20, 30, 40}; (descending [4:1] signal)
  stmts.push_back(std::make_unique<IrStmt>(IrStmt{
      .node = AssignIrStmt{.non_blocking = false,
                           .lhs = IrLvalue{.target = SignalLval{.signal = arr_sig},
                                           .width = 64,
                                           .hvl_kind = HvlKind::kDynArray},
                           .rhs = make_dyn_lit()},
      .loc = SourceLoc::Unknown(),
  }));

  // Observe queue local & field sizes and elements.
  stmts.push_back(MakeSigAssign(out_qloc_sz, 32, make_size_call(MakeLocalRead(1, 64, false))));
  stmts.push_back(MakeSigAssign(out_qloc_0, 32,
                                std::make_unique<IrExpr>(IrExpr{
                                    .node = HvlIndexReadIrExpr{.local_slot = 1u,
                                                               .kind = HvlKind::kQueue,
                                                               .key_expr = MakeConst(0, 32)},
                                    .loc = SourceLoc::Unknown(),
                                })));
  stmts.push_back(MakeSigAssign(out_qloc_3, 32,
                                std::make_unique<IrExpr>(IrExpr{
                                    .node = HvlIndexReadIrExpr{.local_slot = 1u,
                                                               .kind = HvlKind::kQueue,
                                                               .key_expr = MakeConst(3, 32)},
                                    .loc = SourceLoc::Unknown(),
                                })));
  stmts.push_back(MakeSigAssign(out_qfld_sz, 32, make_size_call(make_field_read(0, "q_field"))));
  stmts.push_back(
      MakeSigAssign(out_qfld_1, 32,
                    std::make_unique<IrExpr>(IrExpr{
                        .node = HvlIndexReadIrExpr{.handle_expr = make_field_read(0, "q_field"),
                                                   .kind = HvlKind::kQueue,
                                                   .key_expr = MakeConst(1, 32)},
                        .loc = SourceLoc::Unknown(),
                    })));

  // Observe descending [4:1] field, local, and signal indices (`[4] == 10`, `[1] == 40`, `[0] ==
  // OOB`).
  stmts.push_back(
      MakeSigAssign(out_afld_4, 32,
                    std::make_unique<IrExpr>(IrExpr{
                        .node = HvlIndexReadIrExpr{.handle_expr = make_field_read(0, "arr_field"),
                                                   .kind = HvlKind::kDynArray,
                                                   .key_expr = MakeConst(4, 32)},
                        .loc = SourceLoc::Unknown(),
                    })));
  stmts.push_back(
      MakeSigAssign(out_afld_1, 32,
                    std::make_unique<IrExpr>(IrExpr{
                        .node = HvlIndexReadIrExpr{.handle_expr = make_field_read(0, "arr_field"),
                                                   .kind = HvlKind::kDynArray,
                                                   .key_expr = MakeConst(1, 32)},
                        .loc = SourceLoc::Unknown(),
                    })));
  stmts.push_back(
      MakeSigAssign(out_afld_0, 32,
                    std::make_unique<IrExpr>(IrExpr{
                        .node = HvlIndexReadIrExpr{.handle_expr = make_field_read(0, "arr_field"),
                                                   .kind = HvlKind::kDynArray,
                                                   .key_expr = MakeConst(0, 32)},
                        .loc = SourceLoc::Unknown(),
                    })));
  stmts.push_back(MakeSigAssign(out_aloc_4, 32,
                                std::make_unique<IrExpr>(IrExpr{
                                    .node = HvlIndexReadIrExpr{.local_slot = 2u,
                                                               .kind = HvlKind::kDynArray,
                                                               .key_expr = MakeConst(4, 32)},
                                    .loc = SourceLoc::Unknown(),
                                })));
  stmts.push_back(MakeSigAssign(out_aloc_1, 32,
                                std::make_unique<IrExpr>(IrExpr{
                                    .node = HvlIndexReadIrExpr{.local_slot = 2u,
                                                               .kind = HvlKind::kDynArray,
                                                               .key_expr = MakeConst(1, 32)},
                                    .loc = SourceLoc::Unknown(),
                                })));
  stmts.push_back(MakeSigAssign(out_asig_4, 32,
                                std::make_unique<IrExpr>(IrExpr{
                                    .node = HvlIndexReadIrExpr{.handle_sig = arr_sig,
                                                               .kind = HvlKind::kDynArray,
                                                               .key_expr = MakeConst(4, 32)},
                                    .loc = SourceLoc::Unknown(),
                                })));
  stmts.push_back(MakeSigAssign(out_asig_1, 32,
                                std::make_unique<IrExpr>(IrExpr{
                                    .node = HvlIndexReadIrExpr{.handle_sig = arr_sig,
                                                               .kind = HvlKind::kDynArray,
                                                               .key_expr = MakeConst(1, 32)},
                                    .loc = SourceLoc::Unknown(),
                                })));
  // Call `fill_q(q_ref_sig)` -> verifies `WriteRefBinding` forwards `rhs_hvl_kind = kDynArray`.
  {
    std::vector<IrExprPtr> cargs;
    cargs.push_back(MakeSigRead(q_ref_sig));
    std::vector<std::optional<IrLvalue>> clvals;
    clvals.push_back(IrLvalue{
        .target = SignalLval{.signal = q_ref_sig}, .width = 64, .hvl_kind = HvlKind::kQueue});
    stmts.push_back(std::make_unique<IrStmt>(IrStmt{
        .node =
            TaskCallIrStmt{
                .subprogram_id = 0, .args = std::move(cargs), .arg_lvals = std::move(clvals)},
        .loc = SourceLoc::Unknown(),
    }));
  }
  stmts.push_back(MakeSigAssign(out_qref_sz, 32, make_size_call(MakeSigRead(q_ref_sig))));
  stmts.push_back(MakeSigAssign(out_qref_2, 32,
                                std::make_unique<IrExpr>(IrExpr{
                                    .node = HvlIndexReadIrExpr{.handle_sig = q_ref_sig,
                                                               .kind = HvlKind::kQueue,
                                                               .key_expr = MakeConst(2, 32)},
                                    .loc = SourceLoc::Unknown(),
                                })));
  // Call `obj.check_arr('{10, 20, 30, 40})` -> verifies HVL method call clones fixed bounds.
  {
    std::vector<IrExprPtr> margs;
    margs.push_back(make_dyn_lit());
    stmts.push_back(std::make_unique<IrStmt>(IrStmt{
        .node = std::make_unique<HvlMethodCallIrStmt>(
            HvlMethodCallIrStmt{.receiver = MakeLocalRead(0, 64, false),
                                .method = "check_arr",
                                .args = std::move(margs)}),
        .loc = SourceLoc::Unknown(),
    }));
  }
  // NBA `q_nba_sig <= '{10, 20, 30, 40}` then `#1` read -> verifies `ScheduleNbaLvalue` conversion.
  stmts.push_back(std::make_unique<IrStmt>(IrStmt{
      .node = AssignIrStmt{.non_blocking = true,
                           .lhs = IrLvalue{.target = SignalLval{.signal = q_nba_sig},
                                           .width = 64,
                                           .hvl_kind = HvlKind::kQueue},
                           .rhs = make_dyn_lit()},
      .loc = SourceLoc::Unknown(),
  }));
  {
    std::vector<IrStmtPtr> post_nba;
    post_nba.push_back(MakeSigAssign(out_qnba_sz, 32, make_size_call(MakeSigRead(q_nba_sig))));
    post_nba.push_back(MakeSigAssign(out_qnba_3, 32,
                                     std::make_unique<IrExpr>(IrExpr{
                                         .node = HvlIndexReadIrExpr{.handle_sig = q_nba_sig,
                                                                    .kind = HvlKind::kQueue,
                                                                    .key_expr = MakeConst(3, 32)},
                                         .loc = SourceLoc::Unknown(),
                                     })));
    post_nba.push_back(std::make_unique<IrStmt>(IrStmt{
        .node = FinishIrStmt{.is_stop = false},
        .loc = SourceLoc::Unknown(),
    }));
    stmts.push_back(std::make_unique<IrStmt>(IrStmt{
        .node = DelayIrStmt{.delay = MakeConst(1, 64), .body = MakeBlock(std::move(post_nba))},
        .loc = SourceLoc::Unknown(),
    }));
  }

  d.processes.push_back(SimProcess{
      .id = ProcessId(0),
      .scope = ScopeId(0),
      .kind = SimProcessKind::kInitial,
      .locals = std::move(proc_locals),
      .body = MakeBlock(std::move(stmts)),
  });

  Kernel k(d);
  auto r = k.Run();
  ASSERT_TRUE(r.has_value()) << r.error().Format();
  EXPECT_EQ(k.State().ReadEffective(out_qloc_sz)->ToU64().value_or(0), 4u);
  EXPECT_EQ(k.State().ReadEffective(out_qloc_0)->ToU64().value_or(0), 10u);
  EXPECT_EQ(k.State().ReadEffective(out_qloc_3)->ToU64().value_or(0), 40u);
  EXPECT_EQ(k.State().ReadEffective(out_qfld_sz)->ToU64().value_or(0), 4u);
  EXPECT_EQ(k.State().ReadEffective(out_qfld_1)->ToU64().value_or(0), 20u);
  EXPECT_EQ(k.State().ReadEffective(out_afld_4)->ToU64().value_or(0), 10u);
  EXPECT_EQ(k.State().ReadEffective(out_afld_1)->ToU64().value_or(0), 40u);
  EXPECT_EQ(k.State().ReadEffective(out_afld_0)->ToU64().value_or(99), 0u);
  EXPECT_EQ(k.State().ReadEffective(out_aloc_4)->ToU64().value_or(0), 10u);
  EXPECT_EQ(k.State().ReadEffective(out_aloc_1)->ToU64().value_or(0), 40u);
  EXPECT_EQ(k.State().ReadEffective(out_asig_4)->ToU64().value_or(0), 10u);
  EXPECT_EQ(k.State().ReadEffective(out_asig_1)->ToU64().value_or(0), 40u);
  EXPECT_EQ(k.State().ReadEffective(out_qref_sz)->ToU64().value_or(0), 4u);
  EXPECT_EQ(k.State().ReadEffective(out_qref_2)->ToU64().value_or(0), 30u);
  EXPECT_EQ(k.State().ReadEffective(out_meth_4)->ToU64().value_or(0), 10u);
  EXPECT_EQ(k.State().ReadEffective(out_meth_1)->ToU64().value_or(0), 40u);
  EXPECT_EQ(k.State().ReadEffective(out_qnba_sz)->ToU64().value_or(0), 4u);
  EXPECT_EQ(k.State().ReadEffective(out_qnba_3)->ToU64().value_or(0), 40u);
}

}  // namespace
