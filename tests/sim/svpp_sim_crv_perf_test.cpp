// =============================================================================
// tests/sim/svpp_sim_crv_perf_test.cpp — Pure-IR/Sim/CRAVE Performance &
// Correctness Regression Suite (Zero `svpp_frontend` Dependency)
// =============================================================================

#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <limits>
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
        .node = std::make_unique<HvlMethodCallIrExpr>(
            HvlMethodCallIrExpr{.receiver = std::move(recv), .method = "size"}),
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

TEST(SvppSimCrvPerfTest, BenchBatchFlopWakeup10K) {
  constexpr uint32_t kNumFlops = 10000u;
  constexpr uint64_t kNumPosedges = 500u;  // 1,000 clock toggles (period = 10, #5 half-period).

  SimDesign d;
  d.scopes.push_back(SimScope{.id = ScopeId(0), .name = "top", .full_path = "top"});
  d.InsertScopePath(ScopeId(0));

  const SignalId clk = AddSig(d, ScopeId(0), "clk", 1, 0);
  d.signals[clk.Index()].four_state = false;

  std::vector<SignalId> flops;
  flops.reserve(kNumFlops);
  for (uint32_t i = 0; i < kNumFlops; ++i) {
    const SignalId q = AddSig(d, ScopeId(0), "q_" + std::to_string(i), 32, 0);
    d.signals[q.Index()].four_state = false;
    flops.push_back(q);
  }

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

  // Processes 1..10000: pure `always_ff @(posedge clk) q_i <= q_i + (i + 1);`
  for (uint32_t i = 0; i < kNumFlops; ++i) {
    const SignalId q = flops[i];
    auto body = std::make_unique<IrStmt>(IrStmt{
        .node =
            EventWaitIrStmt{
                .events = {Sensitivity{.signal = clk, .edge = IrEdge::kPosedge}},
                .body = MakeSigAssign(
                    q, 32, MakeBin(IrBinaryOp::kAdd, MakeSigRead(q), MakeConst(i + 1u, 32)), true),
            },
        .loc = SourceLoc::Unknown(),
    });
    d.processes.push_back(SimProcess{
        .id = ProcessId(static_cast<uint32_t>(d.processes.size())),
        .scope = ScopeId(0),
        .kind = SimProcessKind::kAlwaysFf,
        .body = std::move(body),
    });
  }

  // Stop after 1,000 clock toggles (500 posedges at t=5,15,...,4995; stop at t=5000).
  {
    auto fin = std::make_unique<IrStmt>(IrStmt{
        .node = FinishIrStmt{.is_stop = false},
        .loc = SourceLoc::Unknown(),
    });
    auto body = std::make_unique<IrStmt>(IrStmt{
        .node = DelayIrStmt{.delay = MakeConst(kNumPosedges * 10u, 64), .body = std::move(fin)},
        .loc = SourceLoc::Unknown(),
    });
    d.processes.push_back(SimProcess{
        .id = ProcessId(static_cast<uint32_t>(d.processes.size())),
        .scope = ScopeId(0),
        .kind = SimProcessKind::kInitial,
        .body = std::move(body),
    });
  }

  RunOptions scalar_opts;
  scalar_opts.backend = BackendKind::kCpuScalar;
  const auto ts0 = std::chrono::steady_clock::now();
  Kernel k_scalar(d, scalar_opts);
  auto rs = k_scalar.Run();
  const auto scalar_us =
      std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - ts0)
          .count();
  ASSERT_TRUE(rs.has_value()) << rs.error().Format();

  RunOptions par_opts;
  par_opts.backend = BackendKind::kCpuParallel;
  par_opts.threads = 4;
  const auto tp0 = std::chrono::steady_clock::now();
  Kernel k_par(d, par_opts);
  auto rp = k_par.Run();
  const auto par_us =
      std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - tp0)
          .count();
  ASSERT_TRUE(rp.has_value()) << rp.error().Format();

  for (uint32_t i = 0; i < kNumFlops; ++i) {
    const uint32_t expected = static_cast<uint32_t>(kNumPosedges * (i + 1u));
    const uint64_t sv = k_scalar.State().ReadEffective(flops[i])->ToU64().value_or(0);
    const uint64_t pv = k_par.State().ReadEffective(flops[i])->ToU64().value_or(0);
    ASSERT_EQ(sv, expected) << "scalar mismatch at flop " << i;
    ASSERT_EQ(pv, expected) << "parallel mismatch at flop " << i;
  }
  std::printf("[BENCH] BatchFlopWakeup10K (10K FFs, 1K toggles): scalar=%.2f ms parallel=%.2f ms\n",
              static_cast<double>(scalar_us) / 1000.0, static_cast<double>(par_us) / 1000.0);
}

TEST(SvppSimCrvPerfTest, BatchFlopWakeupSoundnessCorners) {
  // 1. Multi-edge same delta (`posedge clk` + `negedge rst_n`) fires ONCE,
  //    same-delta glitch (`clk`: 0->1->0->1) fires ONCE,
  //    and comb-triggered secondary clock (`assign gclk = clk & en`) fires in delta d+1.
  {
    SimDesign d;
    d.scopes.push_back(SimScope{.id = ScopeId(0), .name = "top", .full_path = "top"});
    d.InsertScopePath(ScopeId(0));

    const SignalId clk = AddSig(d, ScopeId(0), "clk", 1, 0);
    const SignalId rst_n = AddSig(d, ScopeId(0), "rst_n", 1, 1);
    const SignalId en = AddSig(d, ScopeId(0), "en", 1, 1);
    const SignalId gclk = AddSig(d, ScopeId(0), "gclk", 1, 0);
    const SignalId multi_cnt = AddSig(d, ScopeId(0), "multi_cnt", 32, 0);
    const SignalId glitch_clk = AddSig(d, ScopeId(0), "glitch_clk", 1, 0);
    const SignalId glitch_cnt = AddSig(d, ScopeId(0), "glitch_cnt", 32, 0);
    const SignalId stage1 = AddSig(d, ScopeId(0), "stage1", 32, 0);
    const SignalId stage2 = AddSig(d, ScopeId(0), "stage2", 32, 0);

    // `assign gclk = clk & en;`
    {
      d.processes.push_back(SimProcess{
          .id = ProcessId(static_cast<uint32_t>(d.processes.size())),
          .scope = ScopeId(0),
          .kind = SimProcessKind::kContinuousAssign,
          .sensitivity = {Sensitivity{.signal = clk, .edge = IrEdge::kLevel},
                          Sensitivity{.signal = en, .edge = IrEdge::kLevel}},
          .body = MakeSigAssign(gclk, 1,
                                MakeBin(IrBinaryOp::kBitAnd, MakeSigRead(clk), MakeSigRead(en))),
          .write_signals = {gclk},
      });
    }
    // `always_ff @(posedge clk or negedge rst_n) multi_cnt <= multi_cnt + 1;`
    {
      auto body = std::make_unique<IrStmt>(IrStmt{
          .node =
              EventWaitIrStmt{
                  .events = {Sensitivity{.signal = clk, .edge = IrEdge::kPosedge},
                             Sensitivity{.signal = rst_n, .edge = IrEdge::kNegedge}},
                  .body = MakeSigAssign(
                      multi_cnt, 32,
                      MakeBin(IrBinaryOp::kAdd, MakeSigRead(multi_cnt), MakeConst(1)), true),
              },
          .loc = SourceLoc::Unknown(),
      });
      d.processes.push_back(SimProcess{
          .id = ProcessId(static_cast<uint32_t>(d.processes.size())),
          .scope = ScopeId(0),
          .kind = SimProcessKind::kAlwaysFf,
          .body = std::move(body),
      });
    }
    // `always_ff @(posedge glitch_clk) glitch_cnt <= glitch_cnt + 1;`
    {
      auto body = std::make_unique<IrStmt>(IrStmt{
          .node =
              EventWaitIrStmt{
                  .events = {Sensitivity{.signal = glitch_clk, .edge = IrEdge::kPosedge}},
                  .body = MakeSigAssign(
                      glitch_cnt, 32,
                      MakeBin(IrBinaryOp::kAdd, MakeSigRead(glitch_cnt), MakeConst(1)), true),
              },
          .loc = SourceLoc::Unknown(),
      });
      d.processes.push_back(SimProcess{
          .id = ProcessId(static_cast<uint32_t>(d.processes.size())),
          .scope = ScopeId(0),
          .kind = SimProcessKind::kAlwaysFf,
          .body = std::move(body),
      });
    }
    // `always_ff @(posedge clk) stage1 <= stage1 + 1;`
    {
      auto body = std::make_unique<IrStmt>(IrStmt{
          .node =
              EventWaitIrStmt{
                  .events = {Sensitivity{.signal = clk, .edge = IrEdge::kPosedge}},
                  .body = MakeSigAssign(
                      stage1, 32, MakeBin(IrBinaryOp::kAdd, MakeSigRead(stage1), MakeConst(1)),
                      true),
              },
          .loc = SourceLoc::Unknown(),
      });
      d.processes.push_back(SimProcess{
          .id = ProcessId(static_cast<uint32_t>(d.processes.size())),
          .scope = ScopeId(0),
          .kind = SimProcessKind::kAlwaysFf,
          .body = std::move(body),
      });
    }
    // `always_ff @(posedge gclk) stage2 <= stage2 + 1;`
    {
      auto body = std::make_unique<IrStmt>(IrStmt{
          .node =
              EventWaitIrStmt{
                  .events = {Sensitivity{.signal = gclk, .edge = IrEdge::kPosedge}},
                  .body = MakeSigAssign(
                      stage2, 32, MakeBin(IrBinaryOp::kAdd, MakeSigRead(stage2), MakeConst(1)),
                      true),
              },
          .loc = SourceLoc::Unknown(),
      });
      d.processes.push_back(SimProcess{
          .id = ProcessId(static_cast<uint32_t>(d.processes.size())),
          .scope = ScopeId(0),
          .kind = SimProcessKind::kAlwaysFf,
          .body = std::move(body),
      });
    }
    // Stimulus process:
    // t=5: clk=1; rst_n=0; (both edges same delta -> multi_cnt+=1 once; gclk rises in next delta)
    // t=10: glitch_clk=1; glitch_clk=0; glitch_clk=1; (same-delta glitch -> glitch_cnt+=1 once)
    // t=15: clk=0; en=0;
    // t=20: clk=1; (en=0 so gclk stays 0 -> stage1=2, stage2 stays 1)
    // t=25: $finish;
    {
      std::vector<IrStmtPtr> stmts;
      {
        std::vector<IrStmtPtr> s5;
        s5.push_back(MakeSigAssign(clk, 1, MakeConst(1, 1)));
        s5.push_back(MakeSigAssign(rst_n, 1, MakeConst(0, 1)));
        stmts.push_back(std::make_unique<IrStmt>(IrStmt{
            .node = DelayIrStmt{.delay = MakeConst(5, 64), .body = MakeBlock(std::move(s5))},
            .loc = SourceLoc::Unknown(),
        }));
      }
      {
        std::vector<IrStmtPtr> s10;
        s10.push_back(MakeSigAssign(glitch_clk, 1, MakeConst(1, 1)));
        s10.push_back(MakeSigAssign(glitch_clk, 1, MakeConst(0, 1)));
        s10.push_back(MakeSigAssign(glitch_clk, 1, MakeConst(1, 1)));
        stmts.push_back(std::make_unique<IrStmt>(IrStmt{
            .node = DelayIrStmt{.delay = MakeConst(5, 64), .body = MakeBlock(std::move(s10))},
            .loc = SourceLoc::Unknown(),
        }));
      }
      {
        std::vector<IrStmtPtr> s15;
        s15.push_back(MakeSigAssign(clk, 1, MakeConst(0, 1)));
        s15.push_back(MakeSigAssign(en, 1, MakeConst(0, 1)));
        stmts.push_back(std::make_unique<IrStmt>(IrStmt{
            .node = DelayIrStmt{.delay = MakeConst(5, 64), .body = MakeBlock(std::move(s15))},
            .loc = SourceLoc::Unknown(),
        }));
      }
      stmts.push_back(std::make_unique<IrStmt>(IrStmt{
          .node = DelayIrStmt{.delay = MakeConst(5, 64),
                              .body = MakeSigAssign(clk, 1, MakeConst(1, 1))},
          .loc = SourceLoc::Unknown(),
      }));
      stmts.push_back(std::make_unique<IrStmt>(IrStmt{
          .node = DelayIrStmt{.delay = MakeConst(5, 64),
                              .body = std::make_unique<IrStmt>(
                                  IrStmt{.node = FinishIrStmt{.is_stop = false}})},
          .loc = SourceLoc::Unknown(),
      }));
      d.processes.push_back(SimProcess{
          .id = ProcessId(static_cast<uint32_t>(d.processes.size())),
          .scope = ScopeId(0),
          .kind = SimProcessKind::kInitial,
          .body = MakeBlock(std::move(stmts)),
      });
    }

    struct DeltaCaptureHook final : PhaseHook {
      SignalId clk_sig;
      SignalId gclk_sig;
      uint32_t clk_delta_t5 = 0;
      uint32_t gclk_delta_t5 = 0;
      void OnValueChange(uint64_t time, uint32_t delta, SignalId sig, const Logic4&,
                         ProcessId) override {
        if (time == 5u && sig == clk_sig && clk_delta_t5 == 0u) {
          clk_delta_t5 = delta;
        }
        if (time == 5u && sig == gclk_sig && gclk_delta_t5 == 0u) {
          gclk_delta_t5 = delta;
        }
      }
    } hook;
    hook.clk_sig = clk;
    hook.gclk_sig = gclk;

    Kernel k(d);
    k.SetPhaseHook(&hook);
    auto r = k.Run();
    ASSERT_TRUE(r.has_value()) << r.error().Format();
    EXPECT_EQ(k.State().ReadEffective(multi_cnt)->ToU64().value_or(0), 2u);  // t=5 (once) + t=20
    EXPECT_EQ(k.State().ReadEffective(glitch_cnt)->ToU64().value_or(0), 1u);
    EXPECT_EQ(k.State().ReadEffective(stage1)->ToU64().value_or(0), 2u);
    EXPECT_EQ(k.State().ReadEffective(stage2)->ToU64().value_or(0), 1u);
    EXPECT_GT(hook.clk_delta_t5, 0u);
    EXPECT_GT(hook.gclk_delta_t5, hook.clk_delta_t5);
  }

  // 2. Debugger watchpoint hit & resume + Snapshot capture/restore on batch FFs.
  {
    SimDesign d;
    d.scopes.push_back(SimScope{.id = ScopeId(0), .name = "top", .full_path = "top"});
    d.InsertScopePath(ScopeId(0));

    const SignalId clk = AddSig(d, ScopeId(0), "clk", 1, 0);
    const SignalId q = AddSig(d, ScopeId(0), "q", 32, 0);
    d.processes.push_back(SimProcess{
        .id = ProcessId(0),
        .scope = ScopeId(0),
        .kind = SimProcessKind::kAlways,
        .body = std::make_unique<IrStmt>(IrStmt{
            .node = DelayIrStmt{.delay = MakeConst(5, 64),
                                .body = MakeSigAssign(
                                    clk, 1, MakeUnary(IrUnaryOp::kBitNot, MakeSigRead(clk)))},
            .loc = SourceLoc::Unknown(),
        }),
    });
    d.processes.push_back(SimProcess{
        .id = ProcessId(1),
        .scope = ScopeId(0),
        .kind = SimProcessKind::kAlwaysFf,
        .body = std::make_unique<IrStmt>(IrStmt{
            .node =
                EventWaitIrStmt{
                    .events = {Sensitivity{.signal = clk, .edge = IrEdge::kPosedge}},
                    .body = MakeSigAssign(
                        q, 32, MakeBin(IrBinaryOp::kAdd, MakeSigRead(q), MakeConst(1)), true)},
            .loc = SourceLoc::Unknown(),
        }),
    });
    d.processes.push_back(SimProcess{
        .id = ProcessId(2),
        .scope = ScopeId(0),
        .kind = SimProcessKind::kInitial,
        .body = std::make_unique<IrStmt>(IrStmt{
            .node = DelayIrStmt{.delay = MakeConst(100, 64),
                                .body = std::make_unique<IrStmt>(
                                    IrStmt{.node = FinishIrStmt{.is_stop = false}})},
            .loc = SourceLoc::Unknown(),
        }),
    });

    // Watchpoint hit & resume.
    Kernel k_dbg(d);
    auto wp_id = k_dbg.Debugger().AddWatchpoint(d, "top.q", Logic4::FromU64(32, 3, false));
    ASSERT_TRUE(wp_id.has_value()) << wp_id.error().Format();
    auto r1 = k_dbg.RunUntil(100);
    ASSERT_TRUE(r1.has_value());
    EXPECT_EQ(r1->stop_event.reason, StopReason::kWatchpoint);
    EXPECT_EQ(k_dbg.State().ReadEffective(q)->ToU64().value_or(0), 3u);
    ASSERT_TRUE(k_dbg.Debugger().Remove(*wp_id));
    auto r2 = k_dbg.Run();
    ASSERT_TRUE(r2.has_value());
    EXPECT_EQ(k_dbg.State().ReadEffective(q)->ToU64().value_or(0), 10u);

    // Snapshot capture & restore.
    Kernel k_snap(d);
    auto s1 = k_snap.RunUntil(40);
    ASSERT_TRUE(s1.has_value());
    const uint64_t q_at_40 = k_snap.State().ReadEffective(q)->ToU64().value_or(0);
    EXPECT_EQ(q_at_40, 4u);
    const KernelSnapshot snap = k_snap.CaptureSnapshot();
    auto s2 = k_snap.RunUntil(80);
    ASSERT_TRUE(s2.has_value());
    EXPECT_EQ(k_snap.State().ReadEffective(q)->ToU64().value_or(0), 8u);
    k_snap.RestoreSnapshot(snap);
    EXPECT_EQ(k_snap.State().ReadEffective(q)->ToU64().value_or(0), q_at_40);
  }

  // 3. X-prop (`XPropMode::kXMerge`) & `warn_two_state` bypass verification.
  {
    SimDesign d;
    d.scopes.push_back(SimScope{.id = ScopeId(0), .name = "top", .full_path = "top"});
    d.InsertScopePath(ScopeId(0));

    const SignalId clk = AddSig(d, ScopeId(0), "clk", 1, 0);
    const SignalId din = AddSig(d, ScopeId(0), "din", 8, 0);
    const SignalId q2s = AddSig(d, ScopeId(0), "q2s", 8, 0);
    d.signals[q2s.Index()].four_state = false;

    d.processes.push_back(SimProcess{
        .id = ProcessId(0),
        .scope = ScopeId(0),
        .kind = SimProcessKind::kAlwaysFf,
        .body = std::make_unique<IrStmt>(IrStmt{
            .node =
                EventWaitIrStmt{.events = {Sensitivity{.signal = clk, .edge = IrEdge::kPosedge}},
                                .body = MakeSigAssign(q2s, 8, MakeSigRead(din), true)},
            .loc = SourceLoc::Unknown(),
        }),
    });
    // Drive `din = 8'hxx; #5 clk = 1; #5 clk = 0; #5 clk = 1'bx; #5 $finish;`
    // (`0 -> X` is an ambiguous posedge per IEEE 1800-2023 Table 9-2.)
    std::vector<IrStmtPtr> stmts;
    stmts.push_back(MakeSigAssign(
        din, 8,
        std::make_unique<IrExpr>(IrExpr{.node = ConstExpr{.value = Logic4::AllX(8, false)}})));
    stmts.push_back(std::make_unique<IrStmt>(IrStmt{
        .node =
            DelayIrStmt{.delay = MakeConst(5, 64), .body = MakeSigAssign(clk, 1, MakeConst(1, 1))},
    }));
    stmts.push_back(std::make_unique<IrStmt>(IrStmt{
        .node =
            DelayIrStmt{.delay = MakeConst(5, 64), .body = MakeSigAssign(clk, 1, MakeConst(0, 1))},
    }));
    stmts.push_back(std::make_unique<IrStmt>(IrStmt{
        .node = DelayIrStmt{.delay = MakeConst(5, 64),
                            .body = MakeSigAssign(
                                clk, 1,
                                std::make_unique<IrExpr>(
                                    IrExpr{.node = ConstExpr{.value = Logic4::AllX(1, false)}}))},
    }));
    stmts.push_back(std::make_unique<IrStmt>(IrStmt{
        .node = DelayIrStmt{.delay = MakeConst(5, 64),
                            .body = std::make_unique<IrStmt>(
                                IrStmt{.node = FinishIrStmt{.is_stop = false}})},
    }));
    d.processes.push_back(SimProcess{
        .id = ProcessId(1),
        .scope = ScopeId(0),
        .kind = SimProcessKind::kInitial,
        .body = MakeBlock(std::move(stmts)),
    });

    RunOptions opts_warn;
    opts_warn.xprop.warn_two_state = true;
    Kernel k_warn(d, opts_warn);
    auto rw = k_warn.Run();
    ASSERT_TRUE(rw.has_value()) << rw.error().Format();
    EXPECT_GT(rw->xprop_2state_losses, 0u);

    RunOptions opts_xp;
    opts_xp.xprop.mode = XPropMode::kXMerge;
    opts_xp.xprop.clock_edges = true;
    Kernel k_xp(d, opts_xp);
    auto rx = k_xp.Run();
    ASSERT_TRUE(rx.has_value()) << rx.error().Format();
    EXPECT_GT(rx->xprop_merges, 0u);
  }
}

#ifdef SVPP_HAS_CRAVE
TEST(SvppSimCrvPerfTest, BenchCraveStartupConfig50Fields) {
  ConstraintClassIR cls;
  cls.class_id = ClassId(42);
  cls.name = "Config50";

  uint32_t fidx = 0u;
  // 40 independent constrained fields: ranges, enum/set `inside`, and state-bound constraints.
  for (uint32_t i = 0; i < 40u; ++i) {
    cls.fields.push_back(RandFieldDecl{.name = "f_" + std::to_string(i),
                                       .field_index = fidx++,
                                       .width = (i % 4u == 0u) ? 32u : 16u,
                                       .is_signed = (i % 5u == 0u),
                                       .qual = RandQualifier::kRand});
  }
  // 2 coupled partitions (3 + 2 = 5 fields) + 5 unconstrained fields = 50 rand fields total.
  for (const char* nm : {"c0_a", "c0_b", "c0_sum", "c1_x", "c1_y"}) {
    cls.fields.push_back(RandFieldDecl{.name = nm,
                                       .field_index = fidx++,
                                       .width = 16u,
                                       .is_signed = false,
                                       .qual = RandQualifier::kRand});
  }
  for (uint32_t i = 0; i < 5u; ++i) {
    cls.fields.push_back(RandFieldDecl{.name = "u_" + std::to_string(i),
                                       .field_index = fidx++,
                                       .width = 32u,
                                       .is_signed = false,
                                       .qual = RandQualifier::kRand});
  }
  // Non-rand state bounds.
  cls.fields.push_back(RandFieldDecl{.name = "min_val",
                                     .field_index = fidx++,
                                     .width = 16u,
                                     .is_signed = false,
                                     .qual = RandQualifier::kNone});
  cls.fields.push_back(RandFieldDecl{.name = "max_val",
                                     .field_index = fidx++,
                                     .width = 16u,
                                     .is_signed = false,
                                     .qual = RandQualifier::kNone});

  ConstraintBlockIR c_cfg;
  c_cfg.name = "c_cfg";
  for (uint32_t i = 0; i < 40u; ++i) {
    const std::string fn = "f_" + std::to_string(i);
    const uint32_t w = (i % 4u == 0u) ? 32u : 16u;
    const bool sg = (i % 5u == 0u);
    if (i % 3u == 0u) {
      // Range constraint.
      c_cfg.items.push_back(ConstraintItem{
          .node = ConstraintExprItem{
              .expr = MakeCBin(CBinaryOp::kGe, MakeCVar(fn, w, sg), MakeCConst(10u, w, sg)),
          }});
      c_cfg.items.push_back(ConstraintItem{
          .node = ConstraintExprItem{
              .expr = MakeCBin(CBinaryOp::kLe, MakeCVar(fn, w, sg), MakeCConst(500u, w, sg)),
          }});
    } else if (i % 3u == 1u) {
      // Enum / set `inside { 1, 3, 7, [16:31] }`.
      CInsideExpr ins;
      ins.value = MakeCVar(fn, w, sg);
      ins.ranges.push_back(CInsideRange{.low = MakeCConst(1u, w, sg)});
      ins.ranges.push_back(CInsideRange{.low = MakeCConst(3u, w, sg)});
      ins.ranges.push_back(CInsideRange{.low = MakeCConst(7u, w, sg)});
      ins.ranges.push_back(
          CInsideRange{.low = MakeCConst(16u, w, sg), .high = MakeCConst(31u, w, sg)});
      c_cfg.items.push_back(ConstraintItem{
          .node = ConstraintExprItem{
              .expr = std::make_shared<ConstraintExpr>(ConstraintExpr{.node = std::move(ins)}),
          }});
    } else if (!sg && w == 16u) {
      // State-bound constraint: `min_val <= f_i && f_i < max_val`.
      c_cfg.items.push_back(
          ConstraintItem{.node = ConstraintExprItem{
                             .expr = MakeCBin(CBinaryOp::kGe, MakeCVar(fn, 16u, false),
                                              MakeCVar("min_val", 16u, false)),
                         }});
      c_cfg.items.push_back(
          ConstraintItem{.node = ConstraintExprItem{
                             .expr = MakeCBin(CBinaryOp::kLt, MakeCVar(fn, 16u, false),
                                              MakeCVar("max_val", 16u, false)),
                         }});
    } else {
      c_cfg.items.push_back(ConstraintItem{
          .node = ConstraintExprItem{
              .expr = MakeCBin(CBinaryOp::kLe, MakeCVar(fn, w, sg), MakeCConst(1024u, w, sg)),
          }});
      c_cfg.items.push_back(ConstraintItem{
          .node = ConstraintExprItem{
              .expr = MakeCBin(CBinaryOp::kGe, MakeCVar(fn, w, sg), MakeCConst(0u, w, sg)),
          }});
    }
  }
  // Coupled partition 0: `c0_a <= 100 && c0_b <= 100 && c0_sum == c0_a + c0_b`
  c_cfg.items.push_back(ConstraintItem{
      .node = ConstraintExprItem{
          .expr = MakeCBin(CBinaryOp::kLe, MakeCVar("c0_a", 16u), MakeCConst(100u, 16u)),
      }});
  c_cfg.items.push_back(ConstraintItem{
      .node = ConstraintExprItem{
          .expr = MakeCBin(CBinaryOp::kLe, MakeCVar("c0_b", 16u), MakeCConst(100u, 16u)),
      }});
  c_cfg.items.push_back(ConstraintItem{
      .node = ConstraintExprItem{
          .expr = MakeCBin(CBinaryOp::kEq, MakeCVar("c0_sum", 16u),
                           MakeCBin(CBinaryOp::kAdd, MakeCVar("c0_a", 16u), MakeCVar("c0_b", 16u))),
      }});
  // Coupled partition 1: `c1_x < c1_y && c1_y <= 255`
  c_cfg.items.push_back(ConstraintItem{
      .node = ConstraintExprItem{
          .expr = MakeCBin(CBinaryOp::kLt, MakeCVar("c1_x", 16u), MakeCVar("c1_y", 16u)),
      }});
  c_cfg.items.push_back(ConstraintItem{
      .node = ConstraintExprItem{
          .expr = MakeCBin(CBinaryOp::kLe, MakeCVar("c1_y", 16u), MakeCConst(255u, 16u)),
      }});
  cls.constraints.push_back(std::move(c_cfg));

  SolveRequest req;
  req.class_id = ClassId(42);
  req.object_id = ObjectId(1);
  req.state_values["min_val"] = Logic4::FromU64(16u, 20u, false);
  req.state_values["max_val"] = Logic4::FromU64(16u, 80u, false);

  auto verify_out = [](const SolveOutcome& out, uint64_t lo, uint64_t hi) {
    ASSERT_TRUE(out.sat);
    EXPECT_EQ(out.assignments.size(), 50u);
    const uint64_t a = out.assignments.at("c0_a").ToU64().value_or(0);
    const uint64_t b = out.assignments.at("c0_b").ToU64().value_or(0);
    const uint64_t s = out.assignments.at("c0_sum").ToU64().value_or(0);
    EXPECT_LE(a, 100u);
    EXPECT_LE(b, 100u);
    EXPECT_EQ(s, a + b);
    const uint64_t x = out.assignments.at("c1_x").ToU64().value_or(0);
    const uint64_t y = out.assignments.at("c1_y").ToU64().value_or(0);
    EXPECT_LT(x, y);
    EXPECT_LE(y, 255u);
    const uint64_t f2 = out.assignments.at("f_2").ToU64().value_or(0);
    EXPECT_GE(f2, lo);
    EXPECT_LT(f2, hi);
  };

  auto solver = crave_adapter::CreateCraveSolver(
      crave_adapter::CraveOptions{.backend = crave_adapter::CraveBackend::kZ3, .seed = 2027u});
  ASSERT_TRUE(solver->RegisterClass(cls).has_value());

  // 1. Cold startup solve.
  const auto tc0 = std::chrono::steady_clock::now();
  auto cold_out = solver->Solve(req);
  const auto cold_us =
      std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - tc0)
          .count();
  ASSERT_TRUE(cold_out.has_value()) << cold_out.error().Format();
  verify_out(*cold_out, 20u, 80u);

  // 2. Warm repeated solves.
  const auto tw0 = std::chrono::steady_clock::now();
  for (int i = 0; i < 50; ++i) {
    auto out = solver->Solve(req);
    ASSERT_TRUE(out.has_value()) << out.error().Format();
    verify_out(*out, 20u, 80u);
  }
  const auto warm_us =
      std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - tw0)
          .count();

  // 3. Uncached inline `with { f_0 >= 100 && f_0 <= 120; }` solve.
  SolveRequest inline_req = req;
  ConstraintBlockIR inl;
  inl.name = "inline_with";
  inl.items.push_back(ConstraintItem{
      .node = ConstraintExprItem{
          .expr = MakeCBin(CBinaryOp::kGe, MakeCVar("f_0", 32u, true), MakeCConst(100u, 32u, true)),
      }});
  inl.items.push_back(ConstraintItem{
      .node = ConstraintExprItem{
          .expr = MakeCBin(CBinaryOp::kLe, MakeCVar("f_0", 32u, true), MakeCConst(120u, 32u, true)),
      }});
  inline_req.inline_constraints.push_back(std::move(inl));
  const auto ti0 = std::chrono::steady_clock::now();
  auto inl_out = solver->Solve(inline_req);
  const auto inl_us =
      std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - ti0)
          .count();
  ASSERT_TRUE(inl_out.has_value()) << inl_out.error().Format();
  verify_out(*inl_out, 20u, 80u);
  const int64_t f0 =
      static_cast<int64_t>(inl_out->assignments.at("f_0").Resize(64, true).ToU64().value_or(0));
  EXPECT_GE(f0, 100);
  EXPECT_LE(f0, 120);

  std::printf("[BENCH] CraveStartupConfig50Fields: cold=%.2f ms warm(50)=%.2f ms inline=%.2f ms\n",
              static_cast<double>(cold_us) / 1000.0, static_cast<double>(warm_us) / 1000.0,
              static_cast<double>(inl_us) / 1000.0);
}

TEST(SvppSimCrvPerfTest, CraveDirectSamplerAndWarmCanonicalParity) {
  auto make_unary = [](CUnaryOp op, ConstraintExprPtr operand) {
    return std::make_shared<ConstraintExpr>(
        ConstraintExpr{.node = CUnaryExpr{.op = op, .operand = std::move(operand)}});
  };

  // 1. Direct sampler coverage across 1b/3b/8b/32b/64b signed & unsigned, mixed signedness,
  //    `inside`, `&&`/`||`/`<->`/`!`, live state-var SAT->UNSAT->SAT, and soft priority.
  {
    ConstraintClassIR cls;
    cls.class_id = ClassId(43);
    cls.name = "DirectParity";
    uint32_t fi = 0u;
    cls.fields.push_back(RandFieldDecl{.name = "b1",
                                       .field_index = fi++,
                                       .width = 1,
                                       .is_signed = false,
                                       .qual = RandQualifier::kRand});
    cls.fields.push_back(RandFieldDecl{.name = "u3",
                                       .field_index = fi++,
                                       .width = 3,
                                       .is_signed = false,
                                       .qual = RandQualifier::kRand});
    cls.fields.push_back(RandFieldDecl{.name = "s3",
                                       .field_index = fi++,
                                       .width = 3,
                                       .is_signed = true,
                                       .qual = RandQualifier::kRand});
    cls.fields.push_back(RandFieldDecl{.name = "s8_eq",
                                       .field_index = fi++,
                                       .width = 8,
                                       .is_signed = true,
                                       .qual = RandQualifier::kRand});
    cls.fields.push_back(RandFieldDecl{.name = "u8_lt",
                                       .field_index = fi++,
                                       .width = 8,
                                       .is_signed = false,
                                       .qual = RandQualifier::kRand});
    cls.fields.push_back(RandFieldDecl{.name = "s32",
                                       .field_index = fi++,
                                       .width = 32,
                                       .is_signed = true,
                                       .qual = RandQualifier::kRand});
    cls.fields.push_back(RandFieldDecl{.name = "u64",
                                       .field_index = fi++,
                                       .width = 64,
                                       .is_signed = false,
                                       .qual = RandQualifier::kRand});
    cls.fields.push_back(RandFieldDecl{.name = "s64",
                                       .field_index = fi++,
                                       .width = 64,
                                       .is_signed = true,
                                       .qual = RandQualifier::kRand});
    cls.fields.push_back(RandFieldDecl{.name = "soft_v",
                                       .field_index = fi++,
                                       .width = 8,
                                       .is_signed = false,
                                       .qual = RandQualifier::kRand});
    cls.fields.push_back(RandFieldDecl{.name = "lim",
                                       .field_index = fi++,
                                       .width = 8,
                                       .is_signed = false,
                                       .qual = RandQualifier::kNone});

    ConstraintBlockIR c_hard;
    c_hard.name = "c_hard";
    // 1-bit unsigned boolean equivalence: `(b1 == 1) <-> !(b1 == 0)` and `b1 == 1`
    c_hard.items.push_back(ConstraintItem{
        .node = ConstraintExprItem{
            .expr = MakeCBin(
                CBinaryOp::kIff, MakeCBin(CBinaryOp::kEq, MakeCVar("b1", 1), MakeCConst(1, 1)),
                make_unary(CUnaryOp::kLogNot,
                           MakeCBin(CBinaryOp::kEq, MakeCVar("b1", 1), MakeCConst(0, 1)))),
        }});
    c_hard.items.push_back(
        ConstraintItem{.node = ConstraintExprItem{
                           .expr = MakeCBin(CBinaryOp::kEq, MakeCVar("b1", 1), MakeCConst(1, 1)),
                       }});
    // 3-bit unsigned inside {2, [5:6]} && != 6 -> {2, 5}
    {
      CInsideExpr ins;
      ins.value = MakeCVar("u3", 3);
      ins.ranges.push_back(CInsideRange{.low = MakeCConst(2, 3)});
      ins.ranges.push_back(CInsideRange{.low = MakeCConst(5, 3), .high = MakeCConst(6, 3)});
      c_hard.items.push_back(ConstraintItem{
          .node = ConstraintExprItem{
              .expr =
                  MakeCBin(CBinaryOp::kLogAnd,
                           std::make_shared<ConstraintExpr>(ConstraintExpr{.node = std::move(ins)}),
                           MakeCBin(CBinaryOp::kNeq, MakeCVar("u3", 3), MakeCConst(6, 3))),
          }});
    }
    // 3-bit signed: `s3 < -1 || s3 == 3` -> {-4, -3, -2, 3}
    c_hard.items.push_back(ConstraintItem{
        .node = ConstraintExprItem{
            .expr =
                MakeCBin(CBinaryOp::kLogOr,
                         MakeCBin(CBinaryOp::kLt, MakeCVar("s3", 3, true),
                                  MakeCConst(static_cast<uint64_t>(-1), 3, true)),
                         MakeCBin(CBinaryOp::kEq, MakeCVar("s3", 3, true), MakeCConst(3, 3, true))),
        }});
    // Mixed signed/unsigned 8-bit equality: `s8_eq == 8'hFF` (signed -1 == unsigned 255 in 8b)
    // and mixed signed/unsigned `<` & `<=` (`s8_eq != 8'd0 && s8_eq <= 16'sd10`).
    c_hard.items.push_back(
        ConstraintItem{.node = ConstraintExprItem{
                           .expr = MakeCBin(CBinaryOp::kEq, MakeCVar("s8_eq", 8, true),
                                            MakeCConst(255u, 8, false)),
                       }});
    c_hard.items.push_back(ConstraintItem{
        .node = ConstraintExprItem{
            .expr = MakeCBin(CBinaryOp::kNeq, MakeCVar("s8_eq", 8, true), MakeCConst(0u, 8, false)),
        }});
    c_hard.items.push_back(ConstraintItem{
        .node = ConstraintExprItem{
            .expr = MakeCBin(CBinaryOp::kLe, MakeCVar("s8_eq", 8, true), MakeCConst(10u, 16, true)),
        }});
    // Live state bound: `u8_lt >= 10 && u8_lt < lim`
    c_hard.items.push_back(ConstraintItem{
        .node = ConstraintExprItem{
            .expr = MakeCBin(CBinaryOp::kGe, MakeCVar("u8_lt", 8, false), MakeCConst(10, 8, false)),
        }});
    c_hard.items.push_back(
        ConstraintItem{.node = ConstraintExprItem{
                           .expr = MakeCBin(CBinaryOp::kLt, MakeCVar("u8_lt", 8, false),
                                            MakeCVar("lim", 8, false)),
                       }});
    // 32-bit signed negative range: `s32 >= -1000 && s32 <= -990`
    c_hard.items.push_back(
        ConstraintItem{.node = ConstraintExprItem{
                           .expr = MakeCBin(CBinaryOp::kGe, MakeCVar("s32", 32, true),
                                            MakeCConst(static_cast<uint64_t>(-1000), 32, true)),
                       }});
    c_hard.items.push_back(
        ConstraintItem{.node = ConstraintExprItem{
                           .expr = MakeCBin(CBinaryOp::kLe, MakeCVar("s32", 32, true),
                                            MakeCConst(static_cast<uint64_t>(-990), 32, true)),
                       }});
    // 64-bit unsigned high boundary: `u64 >= 0xFFFF_FFFF_FFFF_FFF0`
    c_hard.items.push_back(
        ConstraintItem{.node = ConstraintExprItem{
                           .expr = MakeCBin(CBinaryOp::kGe, MakeCVar("u64", 64, false),
                                            MakeCConst(0xFFFF'FFFF'FFFF'FFF0ULL, 64, false)),
                       }});
    // 64-bit signed minimum boundary: `s64 <= INT64_MIN + 7`
    c_hard.items.push_back(ConstraintItem{
        .node = ConstraintExprItem{
            .expr = MakeCBin(CBinaryOp::kLe, MakeCVar("s64", 64, true),
                             MakeCConst(static_cast<uint64_t>(INT64_MIN + 7), 64, true)),
        }});
    // Hard range for soft_v: `soft_v <= 20`
    c_hard.items.push_back(
        ConstraintItem{.node = ConstraintExprItem{
                           .expr = MakeCBin(CBinaryOp::kLe, MakeCVar("soft_v", 8, false),
                                            MakeCConst(20, 8, false)),
                       }});
    cls.constraints.push_back(std::move(c_hard));

    // Two conflicting soft constraints on `soft_v`: later (`soft_hi`: == 9) overrides earlier
    // (`soft_lo`: == 5).
    ConstraintBlockIR soft_lo;
    soft_lo.name = "soft_lo";
    soft_lo.is_soft = true;
    soft_lo.items.push_back(ConstraintItem{
        .node = ConstraintExprItem{
            .expr = MakeCBin(CBinaryOp::kEq, MakeCVar("soft_v", 8, false), MakeCConst(5, 8, false)),
            .is_soft = true,
        }});
    cls.constraints.push_back(std::move(soft_lo));

    ConstraintBlockIR soft_hi;
    soft_hi.name = "soft_hi";
    soft_hi.is_soft = true;
    soft_hi.items.push_back(ConstraintItem{
        .node = ConstraintExprItem{
            .expr = MakeCBin(CBinaryOp::kEq, MakeCVar("soft_v", 8, false), MakeCConst(9, 8, false)),
            .is_soft = true,
        }});
    cls.constraints.push_back(std::move(soft_hi));

    auto solver = crave_adapter::CreateCraveSolver(
        crave_adapter::CraveOptions{.backend = crave_adapter::CraveBackend::kZ3, .seed = 555u});
    ASSERT_TRUE(solver->RegisterClass(cls).has_value());

    SolveRequest req;
    req.class_id = ClassId(43);
    req.object_id = ObjectId(1);
    req.state_values["lim"] = Logic4::FromU64(8, 20, false);

    // SAT phase 1.
    for (int i = 0; i < 10; ++i) {
      auto out = solver->Solve(req);
      ASSERT_TRUE(out.has_value() && out->sat);
      EXPECT_EQ(out->assignments.at("b1").ToU64().value_or(0), 1u);
      const uint64_t u3 = out->assignments.at("u3").ToU64().value_or(99);
      EXPECT_TRUE(u3 == 2u || u3 == 5u);
      const int64_t s3 =
          static_cast<int64_t>(out->assignments.at("s3").Resize(64, true).ToU64().value_or(0));
      EXPECT_TRUE(s3 < -1 || s3 == 3);
      const int64_t s8 =
          static_cast<int64_t>(out->assignments.at("s8_eq").Resize(64, true).ToU64().value_or(0));
      EXPECT_EQ(s8, -1);
      const uint64_t u8 = out->assignments.at("u8_lt").ToU64().value_or(0);
      EXPECT_GE(u8, 10u);
      EXPECT_LT(u8, 20u);
      const int64_t s32 =
          static_cast<int64_t>(out->assignments.at("s32").Resize(64, true).ToU64().value_or(0));
      EXPECT_GE(s32, -1000);
      EXPECT_LE(s32, -990);
      EXPECT_GE(out->assignments.at("u64").ToU64().value_or(0), 0xFFFF'FFFF'FFFF'FFF0ULL);
      const int64_t s64 =
          static_cast<int64_t>(out->assignments.at("s64").Resize(64, true).ToU64().value_or(0));
      EXPECT_LE(s64, INT64_MIN + 7);
      EXPECT_EQ(out->assignments.at("soft_v").ToU64().value_or(0), 9u);
      EXPECT_NE(std::ranges::find(out->inactive_softs, "soft_lo"), out->inactive_softs.end());
    }

    // Live state mutation: SAT -> UNSAT -> SAT on the SAME cached template!
    req.state_values["lim"] = Logic4::FromU64(8, 5, false);  // u8_lt >= 10 && u8_lt < 5 -> UNSAT
    {
      auto out = solver->Solve(req);
      ASSERT_TRUE(out.has_value());
      EXPECT_FALSE(out->sat);
      EXPECT_FALSE(out->unsat_cores.empty());
    }
    req.state_values["lim"] = Logic4::FromU64(8, 12, false);  // Back to SAT: u8_lt in {10, 11}
    for (int i = 0; i < 6; ++i) {
      auto out = solver->Solve(req);
      ASSERT_TRUE(out.has_value() && out->sat);
      const uint64_t u8 = out->assignments.at("u8_lt").ToU64().value_or(0);
      EXPECT_GE(u8, 10u);
      EXPECT_LT(u8, 12u);
    }

    // Cached-vs-fresh 100% bit-identity with identical `rng_seed`.
    req.rng_seed = 0x12345678u;
    auto cached_out = solver->Solve(req);
    ASSERT_TRUE(cached_out.has_value() && cached_out->sat);
    auto fresh_solver = crave_adapter::CreateCraveSolver(
        crave_adapter::CraveOptions{.backend = crave_adapter::CraveBackend::kZ3, .seed = 555u});
    ASSERT_TRUE(fresh_solver->RegisterClass(cls).has_value());
    auto fresh_out = fresh_solver->Solve(req);
    ASSERT_TRUE(fresh_out.has_value() && fresh_out->sat);
    EXPECT_EQ(cached_out->assignments, fresh_out->assignments);
  }

  // 2. Direct-sampler UNSAT core MUS minimization (`c_lo` + `c_hi`, excluding unrelated `c_ok`).
  {
    ConstraintClassIR cls;
    cls.class_id = ClassId(44);
    cls.name = "DirectUnsatMus";
    cls.fields.push_back(RandFieldDecl{.name = "x",
                                       .field_index = 0,
                                       .width = 8,
                                       .is_signed = false,
                                       .qual = RandQualifier::kRand});
    cls.fields.push_back(RandFieldDecl{.name = "y",
                                       .field_index = 1,
                                       .width = 8,
                                       .is_signed = false,
                                       .qual = RandQualifier::kRand});
    cls.constraints.push_back(ConstraintBlockIR{
        .name = "c_lo",
        .items = {ConstraintItem{
            .node = ConstraintExprItem{.expr = MakeCBin(CBinaryOp::kGe, MakeCVar("x", 8),
                                                        MakeCConst(100, 8))}}},
    });
    cls.constraints.push_back(ConstraintBlockIR{
        .name = "c_hi",
        .items = {ConstraintItem{
            .node = ConstraintExprItem{.expr = MakeCBin(CBinaryOp::kLe, MakeCVar("x", 8),
                                                        MakeCConst(50, 8))}}},
    });
    cls.constraints.push_back(ConstraintBlockIR{
        .name = "c_ok",
        .items = {ConstraintItem{
            .node = ConstraintExprItem{.expr = MakeCBin(CBinaryOp::kEq, MakeCVar("y", 8),
                                                        MakeCConst(7, 8))}}},
    });
    auto solver = crave_adapter::CreateCraveSolver(
        crave_adapter::CraveOptions{.backend = crave_adapter::CraveBackend::kZ3, .seed = 1u});
    ASSERT_TRUE(solver->RegisterClass(cls).has_value());
    SolveRequest req;
    req.class_id = ClassId(44);
    req.object_id = ObjectId(1);
    auto out = solver->Solve(req);
    ASSERT_TRUE(out.has_value());
    EXPECT_FALSE(out->sat);
    ASSERT_FALSE(out->unsat_cores.empty());
    const std::set<std::string> core(out->unsat_cores[0].begin(), out->unsat_cores[0].end());
    EXPECT_TRUE(core.contains("c_lo"));
    EXPECT_TRUE(core.contains("c_hi"));
    EXPECT_FALSE(core.contains("c_ok"));
  }

  // 3. Warm reused canonical Z3 solver vs fresh Z3 solver bit-identity across coupled partition,
  //    state-variable mutations, and soft-constraint activation flips!
  {
    const ConstraintClassIR cls = MakeBenchPacketClass();
    auto warm = crave_adapter::CreateCraveSolver(
        crave_adapter::CraveOptions{.backend = crave_adapter::CraveBackend::kZ3, .seed = 999u});
    ASSERT_TRUE(warm->RegisterClass(cls).has_value());

    SolveRequest req;
    req.class_id = ClassId(0);
    req.object_id = ObjectId(5);
    // Warm up the template with several solves & state mutations first!
    for (uint64_t lim : {128u, 32u, 20u, 96u}) {
      req.state_values["limit"] = Logic4::FromU64(8, lim, false);
      ASSERT_TRUE(warm->Solve(req)->sat);
    }

    // Now compare warm vs fresh across multiple seeds & state bounds.
    for (uint32_t s : {101u, 202u, 303u, 404u}) {
      req.state_values["limit"] = Logic4::FromU64(8, (s % 2u == 0u) ? 24u : 120u, false);
      req.rng_seed = s;
      auto w_out = warm->Solve(req);
      ASSERT_TRUE(w_out.has_value() && w_out->sat);

      auto fresh = crave_adapter::CreateCraveSolver(
          crave_adapter::CraveOptions{.backend = crave_adapter::CraveBackend::kZ3, .seed = 999u});
      ASSERT_TRUE(fresh->RegisterClass(cls).has_value());
      auto f_out = fresh->Solve(req);
      ASSERT_TRUE(f_out.has_value() && f_out->sat);

      EXPECT_EQ(w_out->assignments, f_out->assignments) << "warm vs fresh mismatch at seed " << s;
      EXPECT_EQ(w_out->array_assignments, f_out->array_assignments)
          << "warm vs fresh array mismatch at seed " << s;
    }
  }

  // 4. Direct-sampler IEEE 1800-2023 §18.5.14 reverse-declaration soft priority when a soft
  //    constraint references a `StateVarRefExpr` (which `maximizePartition()` merges separately).
  {
    auto run_soft_order = [](bool state_ref_last) {
      ConstraintClassIR cls;
      cls.class_id = ClassId(state_ref_last ? 45u : 46u);
      cls.name = state_ref_last ? "DirectSoftStateLast" : "DirectSoftStateMid";
      cls.fields.push_back(RandFieldDecl{.name = "x",
                                         .field_index = 0,
                                         .width = 8,
                                         .is_signed = false,
                                         .qual = RandQualifier::kRand});
      cls.fields.push_back(RandFieldDecl{.name = "lim",
                                         .field_index = 1,
                                         .width = 8,
                                         .is_signed = false,
                                         .qual = RandQualifier::kNone});
      cls.constraints.push_back(ConstraintBlockIR{
          .name = "s_first",
          .items = {ConstraintItem{
              .node = ConstraintExprItem{.expr = MakeCBin(CBinaryOp::kEq, MakeCVar("x", 8),
                                                          MakeCConst(5, 8)),
                                         .is_soft = true}}},
      });
      cls.constraints.push_back(ConstraintBlockIR{
          .name = "s_state",
          .items = {ConstraintItem{
              .node = ConstraintExprItem{.expr = MakeCBin(CBinaryOp::kEq, MakeCVar("x", 8),
                                                          MakeCVar("lim", 8)),
                                         .is_soft = true}}},
      });
      if (!state_ref_last) {
        cls.constraints.push_back(ConstraintBlockIR{
            .name = "s_last",
            .items = {ConstraintItem{
                .node = ConstraintExprItem{.expr = MakeCBin(CBinaryOp::kEq, MakeCVar("x", 8),
                                                            MakeCConst(7, 8)),
                                           .is_soft = true}}},
        });
      }
      auto solver = crave_adapter::CreateCraveSolver(
          crave_adapter::CraveOptions{.backend = crave_adapter::CraveBackend::kZ3, .seed = 17u});
      EXPECT_TRUE(solver->RegisterClass(cls).has_value());
      SolveRequest req;
      req.class_id = cls.class_id;
      req.object_id = ObjectId(1);
      req.state_values["lim"] = Logic4::FromU64(8, 11, false);
      req.rng_seed = 42u;
      return solver->Solve(req);
    };

    auto out_state_last = run_soft_order(true);
    ASSERT_TRUE(out_state_last.has_value() && out_state_last->sat);
    EXPECT_EQ(out_state_last->assignments.at("x").ToU64().value_or(0), 11u);
    EXPECT_NE(std::ranges::find(out_state_last->inactive_softs, "s_first"),
              out_state_last->inactive_softs.end());

    auto out_state_mid = run_soft_order(false);
    ASSERT_TRUE(out_state_mid.has_value() && out_state_mid->sat);
    EXPECT_EQ(out_state_mid->assignments.at("x").ToU64().value_or(0), 7u);
    EXPECT_NE(std::ranges::find(out_state_mid->inactive_softs, "s_state"),
              out_state_mid->inactive_softs.end());
    EXPECT_NE(std::ranges::find(out_state_mid->inactive_softs, "s_first"),
              out_state_mid->inactive_softs.end());
  }
}
#endif

TEST(SvppSimCrvPerfTest, BatchFlopPreInitCheckpointAndMixedNbaParity) {
  // 1. Pre-`Run()` `DepositSignal` on clock must NOT spuriously fire batch FFs at t=0.
  {
    SimDesign d;
    d.scopes.push_back(SimScope{.id = ScopeId(0), .name = "top", .full_path = "top"});
    d.InsertScopePath(ScopeId(0));
    const SignalId clk = AddSig(d, ScopeId(0), "clk", 1, 0);
    const SignalId cnt = AddSig(d, ScopeId(0), "cnt", 32, 0);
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
        .id = ProcessId(0),
        .scope = ScopeId(0),
        .kind = SimProcessKind::kAlwaysFf,
        .body = std::move(body),
    });
    d.processes.push_back(SimProcess{
        .id = ProcessId(1),
        .scope = ScopeId(0),
        .kind = SimProcessKind::kInitial,
        .body = std::make_unique<IrStmt>(IrStmt{
            .node = DelayIrStmt{.delay = MakeConst(10, 64),
                                .body = std::make_unique<IrStmt>(
                                    IrStmt{.node = FinishIrStmt{}, .loc = SourceLoc::Unknown()})},
            .loc = SourceLoc::Unknown(),
        }),
    });

    Kernel k(d, RunOptions{.backend = BackendKind::kCpuScalar});
    ASSERT_TRUE(k.DepositSignal("top.clk", Logic4::FromU64(1, 1, false)).has_value());
    auto res = k.Run();
    ASSERT_TRUE(res.has_value());
    EXPECT_EQ(k.State().ReadEffective(cnt)->ToU64().value_or(99u), 0u)
        << "Pre-Run() DepositSignal on clock must not fire batch FF at t=0";

    // 2. Checkpoint save/load right after an external `DepositSignal` on clock preserves the
    //    pending batch FF edge across restore!
    const auto ckpt_path = std::filesystem::temp_directory_path() / "svpp_batch_ff_pending.ckpt";
    std::error_code ec;
    std::filesystem::remove(ckpt_path, ec);

    Kernel k1(d, RunOptions{.backend = BackendKind::kCpuScalar});
    ASSERT_TRUE(k1.RunUntil(1).has_value());
    EXPECT_EQ(k1.State().ReadEffective(cnt)->ToU64().value_or(99u), 0u);
    ASSERT_TRUE(k1.DepositSignal("top.clk", Logic4::FromU64(1, 1, false)).has_value());
    ASSERT_TRUE(k1.SaveCheckpoint(ckpt_path).has_value());

    Kernel k2(d, RunOptions{.backend = BackendKind::kCpuScalar});
    ASSERT_TRUE(k2.LoadCheckpoint(ckpt_path).has_value());
    ASSERT_TRUE(k2.RunUntil(2).has_value());
    ASSERT_TRUE(k1.RunUntil(2).has_value());
    EXPECT_EQ(k1.State().ReadEffective(cnt)->ToU64().value_or(0u), 1u);
    EXPECT_EQ(k2.State().ReadEffective(cnt)->ToU64().value_or(0u), 1u)
        << "LoadCheckpoint must preserve pending external batch-FF clock edge";
    std::filesystem::remove(ckpt_path, ec);
  }

  // 3. Mixed batch FF + non-batch `iff` FF + `@(edge clk)` NBA last-write-wins parity across
  //    normal (`try_fast_pure`), `warn_two_state` (`!try_fast_pure`), and debugger breakpoint mode.
  {
    SimDesign d;
    d.scopes.push_back(SimScope{.id = ScopeId(0), .name = "top", .full_path = "top"});
    d.InsertScopePath(ScopeId(0));
    const SignalId clk = AddSig(d, ScopeId(0), "clk", 1, 0);
    const SignalId en = AddSig(d, ScopeId(0), "en", 1, 1);
    const SignalId q = AddSig(d, ScopeId(0), "q", 32, 0);
    const SignalId r = AddSig(d, ScopeId(0), "r", 32, 0);

    // P0 (batch FF): `always_ff @(posedge clk) q <= 32'h1111_1111;`
    d.processes.push_back(SimProcess{
        .id = ProcessId(0),
        .scope = ScopeId(0),
        .kind = SimProcessKind::kAlwaysFf,
        .body = std::make_unique<IrStmt>(IrStmt{
            .node =
                EventWaitIrStmt{
                    .events = {Sensitivity{.signal = clk, .edge = IrEdge::kPosedge}},
                    .body = MakeSigAssign(q, 32, MakeConst(0x11111111u, 32), true),
                },
            .loc = SourceLoc::Unknown(),
        }),
    });
    // P1 (non-batch FF with `iff` guard): `always @(posedge clk iff en) q <= 32'h2222_2222;`
    d.processes.push_back(SimProcess{
        .id = ProcessId(1),
        .scope = ScopeId(0),
        .kind = SimProcessKind::kAlways,
        .body = std::make_unique<IrStmt>(IrStmt{
            .node =
                EventWaitIrStmt{
                    .events = {Sensitivity{
                        .signal = clk, .edge = IrEdge::kPosedge, .iff_expr = MakeSigRead(en)}},
                    .body = MakeSigAssign(q, 32, MakeConst(0x22222222u, 32), true),
                },
            .loc = SourceLoc::Unknown(),
        }),
    });
    // P2 (batch FF): `always_ff @(posedge clk) r <= 32'hAAAA_AAAA;`
    d.processes.push_back(SimProcess{
        .id = ProcessId(2),
        .scope = ScopeId(0),
        .kind = SimProcessKind::kAlwaysFf,
        .body = std::make_unique<IrStmt>(IrStmt{
            .node =
                EventWaitIrStmt{
                    .events = {Sensitivity{.signal = clk, .edge = IrEdge::kPosedge}},
                    .body = MakeSigAssign(r, 32, MakeConst(0xAAAAAAAAu, 32), true),
                },
            .loc = SourceLoc::Unknown(),
        }),
    });
    // P3 (non-batch `sb.other` parallel FF): `always @(edge clk) r <= 32'hBBBB_BBBB;`
    d.processes.push_back(SimProcess{
        .id = ProcessId(3),
        .scope = ScopeId(0),
        .kind = SimProcessKind::kAlways,
        .body = std::make_unique<IrStmt>(IrStmt{
            .node =
                EventWaitIrStmt{
                    .events = {Sensitivity{.signal = clk, .edge = IrEdge::kEdge}},
                    .body = MakeSigAssign(r, 32, MakeConst(0xBBBBBBBBu, 32), true),
                },
            .loc = SourceLoc::Unknown(),
        }),
    });
    // Stimulus: `#5 clk = 1; #5 $finish;`
    std::vector<IrStmtPtr> stmts;
    stmts.push_back(std::make_unique<IrStmt>(IrStmt{
        .node =
            DelayIrStmt{.delay = MakeConst(5, 64), .body = MakeSigAssign(clk, 1, MakeConst(1, 1))},
        .loc = SourceLoc::Unknown(),
    }));
    stmts.push_back(std::make_unique<IrStmt>(IrStmt{
        .node = DelayIrStmt{.delay = MakeConst(5, 64),
                            .body = std::make_unique<IrStmt>(
                                IrStmt{.node = FinishIrStmt{}, .loc = SourceLoc::Unknown()})},
        .loc = SourceLoc::Unknown(),
    }));
    d.processes.push_back(SimProcess{
        .id = ProcessId(4),
        .scope = ScopeId(0),
        .kind = SimProcessKind::kInitial,
        .body = MakeBlock(std::move(stmts)),
    });

    auto run_mode = [&](bool warn_2s, bool add_bp) -> std::pair<uint64_t, uint64_t> {
      RunOptions opts;
      opts.backend = BackendKind::kCpuScalar;
      opts.xprop.warn_two_state = warn_2s;
      Kernel k(d, opts);
      if (add_bp) {
        (void)k.Debugger().AddWatchpoint(d, "top.q", Logic4::FromU64(32, 0xDEADBEEFu, false));
      }
      auto res = k.Run();
      EXPECT_TRUE(res.has_value());
      return {k.State().ReadEffective(q)->ToU64().value_or(0u),
              k.State().ReadEffective(r)->ToU64().value_or(0u)};
    };

    const auto fast_res = run_mode(false, false);
    const auto warn_res = run_mode(true, false);
    const auto bp_res = run_mode(false, true);
    EXPECT_EQ(fast_res.first, 0x22222222u);
    EXPECT_EQ(fast_res.second, 0xBBBBBBBBu);
    EXPECT_EQ(fast_res, warn_res) << "Normal vs !try_fast_pure NBA last-write-wins mismatch";
    EXPECT_EQ(fast_res, bp_res) << "Normal vs debugger breakpoint NBA last-write-wins mismatch";
  }
}

TEST(SvppSimCrvPerfTest, BenchSelectivePreponed10KFlopsOneSva) {
  constexpr uint32_t kNumFlops = 10000u;
  constexpr uint32_t kCycles = 200u;

  SimDesign d;
  d.scopes.push_back(SimScope{.id = ScopeId(0), .name = "top", .full_path = "top"});
  d.InsertScopePath(ScopeId(0));

  const SignalId clk = AddSig(d, ScopeId(0), "clk", 1, 0);
  const SignalId req = AddSig(d, ScopeId(0), "req", 1, 0);
  const SignalId gnt = AddSig(d, ScopeId(0), "gnt", 1, 0);
  std::vector<SignalId> flops;
  flops.reserve(kNumFlops);
  for (uint32_t i = 0; i < kNumFlops; ++i) {
    flops.push_back(AddSig(d, ScopeId(0), "q_" + std::to_string(i), 32, i));
  }

  // 10K independent toggling FFs (`always_ff @(posedge clk) q_i <= q_i + 1;`).
  uint32_t pid = 0u;
  for (uint32_t i = 0; i < kNumFlops; ++i) {
    d.processes.push_back(SimProcess{
        .id = ProcessId(pid++),
        .scope = ScopeId(0),
        .kind = SimProcessKind::kAlwaysFf,
        .body = std::make_unique<IrStmt>(IrStmt{
            .node =
                EventWaitIrStmt{
                    .events = {Sensitivity{.signal = clk, .edge = IrEdge::kPosedge}},
                    .body = MakeSigAssign(
                        flops[i], 32, MakeBin(IrBinaryOp::kAdd, MakeSigRead(flops[i]), MakeConst(1)),
                        /*nba=*/true),
                },
            .loc = SourceLoc::Unknown(),
        }),
    });
  }

  // Stimulus: drive req/gnt on negedge, pulse posedge for kCycles cycles.
  // Cycles 10, 50, 100 inject `req=1, gnt=0` (3 expected SVA failures);
  // other even cycles drive `req=1, gnt=1` (non-vacuous passes); odd cycles drive `req=0, gnt=0`.
  std::vector<IrStmtPtr> stim;
  for (uint32_t c = 0; c < kCycles; ++c) {
    const bool fail_cyc = (c == 10u || c == 50u || c == 100u);
    const bool pass_cyc = (!fail_cyc && (c % 2u == 0u));
    const uint64_t r_val = (fail_cyc || pass_cyc) ? 1u : 0u;
    const uint64_t g_val = pass_cyc ? 1u : 0u;
    stim.push_back(std::make_unique<IrStmt>(IrStmt{
        .node = DelayIrStmt{.delay = MakeConst(5, 64),
                            .body = MakeBlock([&]() {
                              std::vector<IrStmtPtr> v;
                              v.push_back(MakeSigAssign(clk, 1, MakeConst(0, 1)));
                              v.push_back(MakeSigAssign(req, 1, MakeConst(r_val, 1)));
                              v.push_back(MakeSigAssign(gnt, 1, MakeConst(g_val, 1)));
                              return v;
                            }())},
        .loc = SourceLoc::Unknown(),
    }));
    stim.push_back(std::make_unique<IrStmt>(IrStmt{
        .node =
            DelayIrStmt{.delay = MakeConst(5, 64), .body = MakeSigAssign(clk, 1, MakeConst(1, 1))},
        .loc = SourceLoc::Unknown(),
    }));
  }
  stim.push_back(std::make_unique<IrStmt>(IrStmt{
      .node = DelayIrStmt{.delay = MakeConst(5, 64),
                          .body = std::make_unique<IrStmt>(
                              IrStmt{.node = FinishIrStmt{}, .loc = SourceLoc::Unknown()})},
      .loc = SourceLoc::Unknown(),
  }));
  d.processes.push_back(SimProcess{
      .id = ProcessId(pid++),
      .scope = ScopeId(0),
      .kind = SimProcessKind::kInitial,
      .body = MakeBlock(std::move(stim)),
  });

  // Single concurrent SVA assertion watching ONLY `req` and `gnt`: `@(posedge clk) req |-> gnt`.
  SimConcurrentAssert sva;
  sva.id = 0u;
  sva.label = "p_req_gnt";
  sva.scope = ScopeId(0);
  sva.kind = AssertKind::kAssert;
  sva.clock_sig = clk;
  sva.clock_edge = IrEdge::kPosedge;
  sva.root_prop = std::make_unique<SvaPropNode>(SvaPropNode{
      .kind = SvaPropNode::Kind::kOverlapImpl,
      .seq = std::make_unique<SvaSeqNode>(
          SvaSeqNode{.kind = SvaSeqNode::Kind::kBool, .expr = MakeSigRead(req)}),
      .rhs = std::make_unique<SvaPropNode>(SvaPropNode{
          .kind = SvaPropNode::Kind::kSequence,
          .seq = std::make_unique<SvaSeqNode>(
              SvaSeqNode{.kind = SvaSeqNode::Kind::kBool, .expr = MakeSigRead(gnt)}),
      }),
  });
  d.assertions.push_back(std::move(sva));

  // Timed unprofiled run (pure throughput measurement).
  const auto t0 = std::chrono::steady_clock::now();
  Kernel k_perf(d, RunOptions{.backend = BackendKind::kCpuScalar});
  auto r_perf = k_perf.Run();
  const auto dt_us =
      std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0)
          .count();
  ASSERT_TRUE(r_perf.has_value()) << r_perf.error().Format();
  EXPECT_EQ(r_perf->assertions_failed, 3u);
  EXPECT_EQ(r_perf->assertions_passed, (kCycles / 2u) - 3u);
  EXPECT_EQ(k_perf.State().ReadEffective(flops.front())->ToU64().value_or(0u), kCycles);
  EXPECT_EQ(k_perf.State().ReadEffective(flops.back())->ToU64().value_or(0u),
            (kNumFlops - 1u) + kCycles);

  // Profiled run to verify exact preponed sync count.
  RunOptions prof_opts;
  prof_opts.backend = BackendKind::kCpuScalar;
  prof_opts.profile.phase_profile = true;
  Kernel k_prof(d, prof_opts);
  auto r_prof = k_prof.Run();
  ASSERT_TRUE(r_prof.has_value()) << r_prof.error().Format();
  EXPECT_EQ(r_prof->assertions_failed, 3u);
  EXPECT_EQ(r_prof->assertions_passed, (kCycles / 2u) - 3u);
  const ProfileReport rep = k_prof.CaptureProfileReport();
  const auto& ps = rep.phase_stats;
  EXPECT_TRUE(ps.enabled);
  EXPECT_GT(ps.preponed_sync_calls, kCycles);
  // Selective Preponed sync must touch ONLY the 2 watched signals (`req`, `gnt`), never all 10K!
  EXPECT_GT(ps.total_dirty_signals_synced, 0u);
  EXPECT_LE(ps.total_dirty_signals_synced, (kCycles * 2u) + 8u)
      << "Selective Preponed sync unexpectedly touched unwatched 10K flops";
  std::printf(
      "[BENCH] SelectivePreponed10KFlopsOneSva (10K FFs, 1 SVA, %u cyc): time=%.2f ms "
      "preponed_ms=%.2f calls=%llu dirty_synced=%llu\n",
      kCycles, static_cast<double>(dt_us) / 1000.0, static_cast<double>(ps.preponed_sync_ns) * 1e-6,
      static_cast<unsigned long long>(ps.preponed_sync_calls),
      static_cast<unsigned long long>(ps.total_dirty_signals_synced));

  // Verify selective Preponed array sync keeps an unwatched 64K-element SRAM unallocated in
  // `preponed_state` while faithfully syncing a small watched array referenced in SVA.
  {
    SimDesign da;
    da.scopes.push_back(SimScope{.id = ScopeId(0), .name = "top", .full_path = "top"});
    da.InsertScopePath(ScopeId(0));
    const SignalId aclk = AddSig(da, ScopeId(0), "clk", 1, 0);
    for (uint32_t i = 0; i < 64u; ++i) {
      (void)AddSig(da, ScopeId(0), "idle_" + std::to_string(i), 32, i);
    }
    const ArrayId small_arr(0u);
    da.arrays.push_back(SimArray{
        .id = small_arr,
        .scope = ScopeId(0),
        .name = "watched_mem",
        .full_path = "top.watched_mem",
        .elem_width = 8,
        .elem_signed = false,
        .elem_four_state = true,
        .dims = {ArrayDimInfo{.left = 0, .right = 3, .count = 4}},
        .total_elems = 4,
        .elem_init = Logic4::Zero(8, false),
    });
    da.InsertArrayPath(small_arr);
    const ArrayId big_arr(1u);
    da.arrays.push_back(SimArray{
        .id = big_arr,
        .scope = ScopeId(0),
        .name = "big_sram",
        .full_path = "top.big_sram",
        .elem_width = 32,
        .elem_signed = false,
        .elem_four_state = true,
        .dims = {ArrayDimInfo{.left = 0, .right = 65535, .count = 65536}},
        .total_elems = 65536,
        .elem_init = Logic4::Zero(32, false),
    });
    da.InsertArrayPath(big_arr);

    auto make_arr_assign = [](ArrayId aid, uint32_t idx, uint32_t w, uint64_t val) {
      auto alv = std::make_unique<ArrayLval>(ArrayLval{.array = aid});
      alv->indices.push_back(MakeConst(idx, 32, false));
      return std::make_unique<IrStmt>(IrStmt{
          .node = AssignIrStmt{.non_blocking = false,
                               .lhs = IrLvalue{.target = std::move(alv), .width = w},
                               .rhs = MakeConst(val, w, false)},
          .loc = SourceLoc::Unknown(),
      });
    };
    std::vector<IrStmtPtr> stmts;
    stmts.push_back(make_arr_assign(big_arr, 100u, 32u, 0xCAFEBABEu));
    stmts.push_back(make_arr_assign(small_arr, 1u, 8u, 1u));
    stmts.push_back(std::make_unique<IrStmt>(IrStmt{
        .node = DelayIrStmt{.delay = MakeConst(5, 64),
                            .body = MakeSigAssign(aclk, 1, MakeConst(1, 1))},
        .loc = SourceLoc::Unknown(),
    }));
    stmts.push_back(std::make_unique<IrStmt>(IrStmt{
        .node = DelayIrStmt{.delay = MakeConst(5, 64),
                            .body = MakeBlock([&]() {
                              std::vector<IrStmtPtr> v;
                              v.push_back(MakeSigAssign(aclk, 1, MakeConst(0, 1)));
                              v.push_back(make_arr_assign(small_arr, 1u, 8u, 0u));
                              return v;
                            }())},
        .loc = SourceLoc::Unknown(),
    }));
    stmts.push_back(std::make_unique<IrStmt>(IrStmt{
        .node = DelayIrStmt{.delay = MakeConst(5, 64),
                            .body = MakeSigAssign(aclk, 1, MakeConst(1, 1))},
        .loc = SourceLoc::Unknown(),
    }));
    stmts.push_back(std::make_unique<IrStmt>(IrStmt{
        .node = DelayIrStmt{.delay = MakeConst(5, 64),
                            .body = std::make_unique<IrStmt>(
                                IrStmt{.node = FinishIrStmt{}, .loc = SourceLoc::Unknown()})},
        .loc = SourceLoc::Unknown(),
    }));
    da.processes.push_back(SimProcess{
        .id = ProcessId(0),
        .scope = ScopeId(0),
        .kind = SimProcessKind::kInitial,
        .body = MakeBlock(std::move(stmts)),
    });

    auto arr_rd = std::make_unique<IrExpr>(IrExpr{
        .node = ArrayReadExpr{.array = small_arr},
        .loc = SourceLoc::Unknown(),
    });
    std::get<ArrayReadExpr>(arr_rd->node).indices.push_back(MakeConst(1u, 32, false));
    SimConcurrentAssert asva;
    asva.id = 0u;
    asva.label = "p_arr_nonzero";
    asva.scope = ScopeId(0);
    asva.kind = AssertKind::kAssert;
    asva.clock_sig = aclk;
    asva.clock_edge = IrEdge::kPosedge;
    asva.root_prop = std::make_unique<SvaPropNode>(SvaPropNode{
        .kind = SvaPropNode::Kind::kSequence,
        .seq = std::make_unique<SvaSeqNode>(
            SvaSeqNode{.kind = SvaSeqNode::Kind::kBool, .expr = std::move(arr_rd)}),
    });
    da.assertions.push_back(std::move(asva));

    Kernel ka(da, RunOptions{.backend = BackendKind::kCpuScalar});
    auto ra = ka.Run();
    ASSERT_TRUE(ra.has_value()) << ra.error().Format();
    EXPECT_EQ(ra->assertions_passed, 1u);
    EXPECT_EQ(ra->assertions_failed, 1u);
    const KernelSnapshot snap = ka.CaptureSnapshot();
    ASSERT_EQ(snap.preponed_state.ArrayCount(), 2u);
    EXPECT_TRUE(snap.preponed_state.ArrayLayouts()[0].storage_allocated);
    EXPECT_FALSE(snap.preponed_state.ArrayLayouts()[1].storage_allocated)
        << "Unwatched 64K SRAM must remain unallocated in selective preponed_state";
  }
}

TEST(SvppSimCrvPerfTest, BenchWorkerUnchangedWriteFilter10KAndSoundness) {
  // Part A: 10K FFs where 90% are written with their unchanged value each cycle, 10% increment.
  {
    constexpr uint32_t kNumFlops = 10000u;
    constexpr uint32_t kCycles = 200u;

    SimDesign d;
    d.scopes.push_back(SimScope{.id = ScopeId(0), .name = "top", .full_path = "top"});
    d.InsertScopePath(ScopeId(0));

    const SignalId clk = AddSig(d, ScopeId(0), "clk", 1, 0);
    std::vector<SignalId> flops;
    flops.reserve(kNumFlops);
    for (uint32_t i = 0; i < kNumFlops; ++i) {
      flops.push_back(AddSig(d, ScopeId(0), "f_" + std::to_string(i), 32, i + 1u));
    }

    uint32_t pid = 0u;
    for (uint32_t i = 0; i < kNumFlops; ++i) {
      // 90% of flops write back their exact current value (`f_i <= f_i`); 10% increment.
      IrExprPtr rhs = (i % 10u == 0u)
                          ? MakeBin(IrBinaryOp::kAdd, MakeSigRead(flops[i]), MakeConst(1))
                          : MakeSigRead(flops[i]);
      d.processes.push_back(SimProcess{
          .id = ProcessId(pid++),
          .scope = ScopeId(0),
          .kind = SimProcessKind::kAlwaysFf,
          .body = std::make_unique<IrStmt>(IrStmt{
              .node =
                  EventWaitIrStmt{
                      .events = {Sensitivity{.signal = clk, .edge = IrEdge::kPosedge}},
                      .body = MakeSigAssign(flops[i], 32, std::move(rhs), /*nba=*/true),
                  },
              .loc = SourceLoc::Unknown(),
          }),
      });
    }

    std::vector<IrStmtPtr> stim;
    for (uint32_t c = 0; c < kCycles; ++c) {
      stim.push_back(std::make_unique<IrStmt>(IrStmt{
          .node = DelayIrStmt{.delay = MakeConst(5, 64),
                              .body = MakeSigAssign(clk, 1, MakeConst(1, 1))},
          .loc = SourceLoc::Unknown(),
      }));
      stim.push_back(std::make_unique<IrStmt>(IrStmt{
          .node = DelayIrStmt{.delay = MakeConst(5, 64),
                              .body = MakeSigAssign(clk, 1, MakeConst(0, 1))},
          .loc = SourceLoc::Unknown(),
      }));
    }
    stim.push_back(std::make_unique<IrStmt>(IrStmt{
        .node = DelayIrStmt{.delay = MakeConst(5, 64),
                            .body = std::make_unique<IrStmt>(
                                IrStmt{.node = FinishIrStmt{}, .loc = SourceLoc::Unknown()})},
        .loc = SourceLoc::Unknown(),
    }));
    d.processes.push_back(SimProcess{
        .id = ProcessId(pid++),
        .scope = ScopeId(0),
        .kind = SimProcessKind::kInitial,
        .body = MakeBlock(std::move(stim)),
    });

    const auto ts0 = std::chrono::steady_clock::now();
    Kernel k_sca(d, RunOptions{.backend = BackendKind::kCpuScalar});
    auto rs = k_sca.Run();
    const auto sca_us = std::chrono::duration_cast<std::chrono::microseconds>(
                            std::chrono::steady_clock::now() - ts0)
                            .count();
    ASSERT_TRUE(rs.has_value()) << rs.error().Format();

    const auto tp0 = std::chrono::steady_clock::now();
    Kernel k_par(d, RunOptions{.backend = BackendKind::kCpuParallel, .threads = 4});
    auto rp = k_par.Run();
    const auto par_us = std::chrono::duration_cast<std::chrono::microseconds>(
                            std::chrono::steady_clock::now() - tp0)
                            .count();
    ASSERT_TRUE(rp.has_value()) << rp.error().Format();

    EXPECT_EQ(k_par.State(), k_sca.State())
        << "Parallel vs scalar state mismatch on 10K 90%-unchanged FFs";
    for (uint32_t i = 0; i < kNumFlops; ++i) {
      const uint64_t expected = (i % 10u == 0u) ? (i + 1u + kCycles) : (i + 1u);
      EXPECT_EQ(k_par.State().ReadEffective(flops[i])->ToU64().value_or(0u), expected);
    }
    std::printf(
        "[BENCH] WorkerUnchangedWriteFilter10K (90%% unchanged, %u cyc): scalar=%.2f ms "
        "parallel=%.2f ms\n",
        kCycles, static_cast<double>(sca_us) / 1000.0, static_cast<double>(par_us) / 1000.0);
  }

  // Part B: Double-NBA soundness (`a <= 1; a <= 0;` when `a` starts at 0) + parallel FF wave.
  // The second write MUST override the first write AND preserve the 0->1->0 edge transitions!
  {
    SimDesign d;
    d.scopes.push_back(SimScope{.id = ScopeId(0), .name = "top", .full_path = "top"});
    d.InsertScopePath(ScopeId(0));

    const SignalId clk = AddSig(d, ScopeId(0), "clk", 1, 0);
    const SignalId a = AddSig(d, ScopeId(0), "a", 32, 0);
    const SignalId rises = AddSig(d, ScopeId(0), "rises", 32, 0);

    // Pad with 1200 simple FFs so parallel FF wave exceeds kParallelCostCutoff.
    uint32_t pid = 0u;
    for (uint32_t i = 0; i < 1200u; ++i) {
      const SignalId q = AddSig(d, ScopeId(0), "pad_" + std::to_string(i), 32, i);
      d.processes.push_back(SimProcess{
          .id = ProcessId(pid++),
          .scope = ScopeId(0),
          .kind = SimProcessKind::kAlwaysFf,
          .body = std::make_unique<IrStmt>(IrStmt{
              .node =
                  EventWaitIrStmt{
                      .events = {Sensitivity{.signal = clk, .edge = IrEdge::kPosedge}},
                      .body = MakeSigAssign(q, 32, MakeSigRead(q), /*nba=*/true),
                  },
              .loc = SourceLoc::Unknown(),
          }),
      });
    }

    // Target process: `always_ff @(posedge clk) begin a <= 32'd1; a <= 32'd0; end`
    std::vector<IrStmtPtr> dbl;
    dbl.push_back(MakeSigAssign(a, 32, MakeConst(1, 32), /*nba=*/true));
    dbl.push_back(MakeSigAssign(a, 32, MakeConst(0, 32), /*nba=*/true));
    d.processes.push_back(SimProcess{
        .id = ProcessId(pid++),
        .scope = ScopeId(0),
        .kind = SimProcessKind::kAlwaysFf,
        .body = std::make_unique<IrStmt>(IrStmt{
            .node =
                EventWaitIrStmt{
                    .events = {Sensitivity{.signal = clk, .edge = IrEdge::kPosedge}},
                    .body = MakeBlock(std::move(dbl)),
                },
            .loc = SourceLoc::Unknown(),
        }),
    });

    // Edge monitor on `a`: `always @(posedge a) rises <= rises + 1;`
    d.processes.push_back(SimProcess{
        .id = ProcessId(pid++),
        .scope = ScopeId(0),
        .kind = SimProcessKind::kAlways,
        .body = std::make_unique<IrStmt>(IrStmt{
            .node =
                EventWaitIrStmt{
                    .events = {Sensitivity{.signal = a, .edge = IrEdge::kPosedge}},
                    .body = MakeSigAssign(
                        rises, 32, MakeBin(IrBinaryOp::kAdd, MakeSigRead(rises), MakeConst(1)),
                        /*nba=*/true),
                },
            .loc = SourceLoc::Unknown(),
        }),
    });

    std::vector<IrStmtPtr> stim;
    for (uint32_t c = 0; c < 10u; ++c) {
      stim.push_back(std::make_unique<IrStmt>(IrStmt{
          .node = DelayIrStmt{.delay = MakeConst(5, 64),
                              .body = MakeSigAssign(clk, 1, MakeConst(1, 1))},
          .loc = SourceLoc::Unknown(),
      }));
      stim.push_back(std::make_unique<IrStmt>(IrStmt{
          .node = DelayIrStmt{.delay = MakeConst(5, 64),
                              .body = MakeSigAssign(clk, 1, MakeConst(0, 1))},
          .loc = SourceLoc::Unknown(),
      }));
    }
    stim.push_back(std::make_unique<IrStmt>(IrStmt{
        .node = DelayIrStmt{.delay = MakeConst(5, 64),
                            .body = std::make_unique<IrStmt>(
                                IrStmt{.node = FinishIrStmt{}, .loc = SourceLoc::Unknown()})},
        .loc = SourceLoc::Unknown(),
    }));
    d.processes.push_back(SimProcess{
        .id = ProcessId(pid++),
        .scope = ScopeId(0),
        .kind = SimProcessKind::kInitial,
        .body = MakeBlock(std::move(stim)),
    });

    Kernel k_sca(d, RunOptions{.backend = BackendKind::kCpuScalar});
    Kernel k_par(d, RunOptions{.backend = BackendKind::kCpuParallel, .threads = 4});
    ASSERT_TRUE(k_sca.Run().has_value());
    ASSERT_TRUE(k_par.Run().has_value());
    EXPECT_EQ(k_par.State(), k_sca.State());
    EXPECT_EQ(k_par.State().ReadEffective(a)->ToU64().value_or(99u), 0u)
        << "Second NBA `a <= 0` must override first NBA `a <= 1`";
    EXPECT_EQ(k_par.State().ReadEffective(rises)->ToU64().value_or(0u),
              k_sca.State().ReadEffective(rises)->ToU64().value_or(0u));
    EXPECT_EQ(k_par.State().ReadEffective(rises)->ToU64().value_or(0u), 10u);
  }

  // Part C: Multi-driver `wire` resolution soundness in parallel comb wave.
  {
    SimDesign d;
    d.scopes.push_back(SimScope{.id = ScopeId(0), .name = "top", .full_path = "top"});
    d.InsertScopePath(ScopeId(0));

    const SignalId sel = AddSig(d, ScopeId(0), "sel", 2, 0);
    const SignalId d0 = AddSig(d, ScopeId(0), "d0", 8, 0);
    const SignalId d1 = AddSig(d, ScopeId(0), "d1", 8, 0);
    const SignalId bus_sig(static_cast<uint32_t>(d.signals.size()));
    const NetId bus_net(0u);
    d.signals.push_back(SimSignal{
        .id = bus_sig,
        .scope = ScopeId(0),
        .name = "bus",
        .full_path = "top.bus",
        .width = 8,
        .is_signed = false,
        .four_state = true,
        .net_kind = NetKind::kWire,
        .init_val = Logic4::AllZ(8, false),
        .backing_net = bus_net,
    });
    d.InsertSignalPath(bus_sig);
    d.nets.push_back(SimNet{
        .id = bus_net,
        .signal = bus_sig,
        .kind = NetKind::kWire,
        .width = 8,
        .drivers = {NetDriverSlot{.id = DriverId(0), .bit_lsb = 0, .width = 8},
                    NetDriverSlot{.id = DriverId(1), .bit_lsb = 0, .width = 8}},
    });

    uint32_t pid = 0u;
    // Two continuous drivers onto `bus` (driver 0 drives `d0` when sel[0] else 8'hZZ,
    // driver 1 drives `d1` when sel[1] else 8'hZZ).
    auto make_z = []() {
      return std::make_unique<IrExpr>(IrExpr{
          .node = ConstExpr{.value = Logic4::AllZ(8, false)},
          .loc = SourceLoc::Unknown(),
      });
    };
    auto make_drv = [&](DriverId did, uint64_t mask, SignalId src) {
      d.processes.push_back(SimProcess{
          .id = ProcessId(pid++),
          .scope = ScopeId(0),
          .kind = SimProcessKind::kContinuousAssign,
          .sensitivity = {Sensitivity{.signal = sel, .edge = IrEdge::kLevel},
                          Sensitivity{.signal = src, .edge = IrEdge::kLevel}},
          .cont_rhs = std::make_unique<IrExpr>(IrExpr{
              .node =
                  TernaryIrExpr{
                      .cond = MakeBin(IrBinaryOp::kBitAnd, MakeSigRead(sel), MakeConst(mask, 2)),
                      .then_expr = MakeSigRead(src),
                      .else_expr = make_z(),
                  },
              .loc = SourceLoc::Unknown(),
          }),
          .cont_net_target = NetDriverTarget{.net = bus_net, .driver = did, .width = 8},
      });
    };
    make_drv(DriverId(0), 1u, d0);
    make_drv(DriverId(1), 2u, d1);

    // Pad with 1200 pure `always_comb` processes so parallel comb wave exceeds kParallelCostCutoff.
    for (uint32_t i = 0; i < 1200u; ++i) {
      const SignalId c_out = AddSig(d, ScopeId(0), "comb_" + std::to_string(i), 8, 0);
      d.processes.push_back(SimProcess{
          .id = ProcessId(pid++),
          .scope = ScopeId(0),
          .kind = SimProcessKind::kAlwaysComb,
          .sensitivity = {Sensitivity{.signal = sel, .edge = IrEdge::kLevel},
                          Sensitivity{.signal = d0, .edge = IrEdge::kLevel}},
          .body = MakeSigAssign(c_out, 8,
                                (i % 10u == 0u) ? MakeSigRead(d0) : MakeConst(0, 8), /*nba=*/false),
      });
    }

    // Exercise: Z+Z -> Z, d0+Z -> 0xA5, d0+d1(same 0xA5) -> 0xA5, d0+d1(0x5A conflict) -> X,
    // then Z+d1(0x5A) -> 0x5A!
    std::vector<IrStmtPtr> stim;
    auto step = [&](uint64_t s_v, uint64_t d0_v, uint64_t d1_v) {
      stim.push_back(std::make_unique<IrStmt>(IrStmt{
          .node = DelayIrStmt{.delay = MakeConst(5, 64),
                              .body = MakeBlock([&]() {
                                std::vector<IrStmtPtr> v;
                                v.push_back(MakeSigAssign(sel, 2, MakeConst(s_v, 2)));
                                v.push_back(MakeSigAssign(d0, 8, MakeConst(d0_v, 8)));
                                v.push_back(MakeSigAssign(d1, 8, MakeConst(d1_v, 8)));
                                return v;
                              }())},
          .loc = SourceLoc::Unknown(),
      }));
    };
    step(0u, 0xA5u, 0xA5u);  // Z
    step(1u, 0xA5u, 0xA5u);  // 0xA5
    step(3u, 0xA5u, 0xA5u);  // 0xA5 (both agree)
    step(3u, 0xA5u, 0x5Au);  // X (conflict)
    step(2u, 0xA5u, 0x5Au);  // 0x5A (drv0 releases to Z, drv1 still holds 0x5A!)
    stim.push_back(std::make_unique<IrStmt>(IrStmt{
        .node = DelayIrStmt{.delay = MakeConst(5, 64),
                            .body = std::make_unique<IrStmt>(
                                IrStmt{.node = FinishIrStmt{}, .loc = SourceLoc::Unknown()})},
        .loc = SourceLoc::Unknown(),
    }));
    d.processes.push_back(SimProcess{
        .id = ProcessId(pid++),
        .scope = ScopeId(0),
        .kind = SimProcessKind::kInitial,
        .body = MakeBlock(std::move(stim)),
    });

    Kernel k_sca(d, RunOptions{.backend = BackendKind::kCpuScalar});
    Kernel k_par(d, RunOptions{.backend = BackendKind::kCpuParallel, .threads = 4});
    ASSERT_TRUE(k_sca.Run().has_value());
    ASSERT_TRUE(k_par.Run().has_value());
    EXPECT_EQ(k_par.State(), k_sca.State())
        << "Multi-driver wire parallel vs scalar state mismatch";
    EXPECT_EQ(k_par.State().ReadEffective(bus_sig)->ToU64().value_or(0u), 0x5Au);
  }
}

TEST(SvppSimCrvPerfTest, ParallelFfUniqueWriterSoundness) {
  // Active-vs-NBA multi-writer invariant: `RunParallelFfWave` must NEVER drop an unchanged NBA
  // `q <= 0` when any other writer in the design (non-parallel `always`, parallel `always_comb`,
  // or expression-side-effect lvalue like `q++`) can mutate `q` before NBA drain.
  SimDesign d;
  d.scopes.push_back(SimScope{.id = ScopeId(0), .name = "top", .full_path = "top"});
  d.InsertScopePath(ScopeId(0));

  const SignalId clk = AddSig(d, ScopeId(0), "clk", 1, 0);
  const SignalId trig = AddSig(d, ScopeId(0), "trig", 1, 0);
  const SignalId q_serial = AddSig(d, ScopeId(0), "q_serial", 32, 0);
  const SignalId q_comb = AddSig(d, ScopeId(0), "q_comb", 32, 0);
  const SignalId q_inc = AddSig(d, ScopeId(0), "q_inc", 32, 0);

  uint32_t pid = 0u;
  // Pad with 1200 simple parallel FFs so the FF wave exceeds kParallelCostCutoff.
  for (uint32_t i = 0; i < 1200u; ++i) {
    const SignalId pad = AddSig(d, ScopeId(0), "pad_" + std::to_string(i), 32, i);
    d.processes.push_back(SimProcess{
        .id = ProcessId(pid++),
        .scope = ScopeId(0),
        .kind = SimProcessKind::kAlwaysFf,
        .body = std::make_unique<IrStmt>(IrStmt{
            .node =
                EventWaitIrStmt{
                    .events = {Sensitivity{.signal = clk, .edge = IrEdge::kPosedge}},
                    .body = MakeSigAssign(pad, 32, MakeSigRead(pad), /*nba=*/true),
                },
            .loc = SourceLoc::Unknown(),
        }),
    });
  }

  // Case 1: `always_ff @(posedge clk) q_serial <= 0;` paired with non-parallel
  // `always @(posedge clk) begin $display("tick"); q_serial = 1; end`
  d.processes.push_back(SimProcess{
      .id = ProcessId(pid++),
      .scope = ScopeId(0),
      .kind = SimProcessKind::kAlwaysFf,
      .body = std::make_unique<IrStmt>(IrStmt{
          .node =
              EventWaitIrStmt{
                  .events = {Sensitivity{.signal = clk, .edge = IrEdge::kPosedge}},
                  .body = MakeSigAssign(q_serial, 32, MakeConst(0, 32), /*nba=*/true),
              },
          .loc = SourceLoc::Unknown(),
      }),
  });
  {
    std::vector<IrStmtPtr> stmts;
    std::vector<IrExprPtr> dargs;
    dargs.push_back(std::make_unique<IrExpr>(IrExpr{
        .node = StringConstExpr{.value = "tick"},
        .loc = SourceLoc::Unknown(),
    }));
    stmts.push_back(std::make_unique<IrStmt>(IrStmt{
        .node = DisplayIrStmt{.kind = DisplayKind::kDisplay, .args = std::move(dargs)},
        .loc = SourceLoc::Unknown(),
    }));
    stmts.push_back(MakeSigAssign(q_serial, 32, MakeConst(1, 32), /*nba=*/false));
    stmts.push_back(MakeSigAssign(trig, 1, MakeConst(1, 1), /*nba=*/false));
    d.processes.push_back(SimProcess{
        .id = ProcessId(pid++),
        .scope = ScopeId(0),
        .kind = SimProcessKind::kAlways,
        .body = std::make_unique<IrStmt>(IrStmt{
            .node =
                EventWaitIrStmt{
                    .events = {Sensitivity{.signal = clk, .edge = IrEdge::kPosedge}},
                    .body = MakeBlock(std::move(stmts)),
                },
            .loc = SourceLoc::Unknown(),
        }),
    });
  }

  // Case 2: `always_ff @(posedge clk) q_comb <= 0;` paired with parallel
  // `always_comb if (trig) q_comb = 1;` (triggered in delta after `ff_wave`, before NBA drain).
  d.processes.push_back(SimProcess{
      .id = ProcessId(pid++),
      .scope = ScopeId(0),
      .kind = SimProcessKind::kAlwaysFf,
      .body = std::make_unique<IrStmt>(IrStmt{
          .node =
              EventWaitIrStmt{
                  .events = {Sensitivity{.signal = clk, .edge = IrEdge::kPosedge}},
                  .body = MakeSigAssign(q_comb, 32, MakeConst(0, 32), /*nba=*/true),
              },
          .loc = SourceLoc::Unknown(),
      }),
  });
  d.processes.push_back(SimProcess{
      .id = ProcessId(pid++),
      .scope = ScopeId(0),
      .kind = SimProcessKind::kAlwaysComb,
      .sensitivity = {Sensitivity{.signal = trig, .edge = IrEdge::kLevel}},
      .body = std::make_unique<IrStmt>(IrStmt{
          .node =
              IfIrStmt{
                  .cond = MakeSigRead(trig),
                  .then_branch = MakeSigAssign(q_comb, 32, MakeConst(1, 32), /*nba=*/false),
              },
          .loc = SourceLoc::Unknown(),
      }),
  });

  // Case 3: `always_ff @(posedge clk) q_inc <= 0;` paired with non-parallel process mutating
  // `q_inc` via `UnaryIrExpr::incdec_lval` (`q_inc++` inside `$display` arg).
  d.processes.push_back(SimProcess{
      .id = ProcessId(pid++),
      .scope = ScopeId(0),
      .kind = SimProcessKind::kAlwaysFf,
      .body = std::make_unique<IrStmt>(IrStmt{
          .node =
              EventWaitIrStmt{
                  .events = {Sensitivity{.signal = clk, .edge = IrEdge::kPosedge}},
                  .body = MakeSigAssign(q_inc, 32, MakeConst(0, 32), /*nba=*/true),
              },
          .loc = SourceLoc::Unknown(),
      }),
  });
  {
    std::vector<IrExprPtr> dargs;
    dargs.push_back(std::make_unique<IrExpr>(IrExpr{
        .node = StringConstExpr{.value = "inc=%0d"},
        .loc = SourceLoc::Unknown(),
    }));
    dargs.push_back(std::make_unique<IrExpr>(IrExpr{
        .node =
            UnaryIrExpr{
                .op = IrUnaryOp::kPostInc,
                .operand = MakeSigRead(q_inc),
                .incdec_lval = std::make_unique<IrLvalue>(IrLvalue{
                    .target = SignalLval{.signal = q_inc},
                    .width = 32,
                    .is_signed = false,
                }),
            },
        .loc = SourceLoc::Unknown(),
    }));
    d.processes.push_back(SimProcess{
        .id = ProcessId(pid++),
        .scope = ScopeId(0),
        .kind = SimProcessKind::kAlways,
        .body = std::make_unique<IrStmt>(IrStmt{
            .node =
                EventWaitIrStmt{
                    .events = {Sensitivity{.signal = clk, .edge = IrEdge::kPosedge}},
                    .body = std::make_unique<IrStmt>(IrStmt{
                        .node = DisplayIrStmt{.kind = DisplayKind::kDisplay,
                                              .args = std::move(dargs)},
                        .loc = SourceLoc::Unknown(),
                    }),
                },
            .loc = SourceLoc::Unknown(),
        }),
    });
  }

  // Stimulus: 8 clock edges, resetting `trig = 0` on negedge so `always_comb` fires every cycle.
  std::vector<IrStmtPtr> stim;
  for (uint32_t c = 0; c < 8u; ++c) {
    stim.push_back(std::make_unique<IrStmt>(IrStmt{
        .node = DelayIrStmt{.delay = MakeConst(5, 64),
                            .body = MakeSigAssign(clk, 1, MakeConst(1, 1))},
        .loc = SourceLoc::Unknown(),
    }));
    std::vector<IrStmtPtr> neg_stmts;
    neg_stmts.push_back(MakeSigAssign(clk, 1, MakeConst(0, 1)));
    neg_stmts.push_back(MakeSigAssign(trig, 1, MakeConst(0, 1)));
    stim.push_back(std::make_unique<IrStmt>(IrStmt{
        .node = DelayIrStmt{.delay = MakeConst(5, 64), .body = MakeBlock(std::move(neg_stmts))},
        .loc = SourceLoc::Unknown(),
    }));
  }
  stim.push_back(std::make_unique<IrStmt>(IrStmt{
      .node = DelayIrStmt{.delay = MakeConst(5, 64),
                          .body = std::make_unique<IrStmt>(
                              IrStmt{.node = FinishIrStmt{}, .loc = SourceLoc::Unknown()})},
      .loc = SourceLoc::Unknown(),
  }));
  d.processes.push_back(SimProcess{
      .id = ProcessId(pid++),
      .scope = ScopeId(0),
      .kind = SimProcessKind::kInitial,
      .body = MakeBlock(std::move(stim)),
  });

  Kernel k_sca(d, RunOptions{.backend = BackendKind::kCpuScalar});
  Kernel k_par(d, RunOptions{.backend = BackendKind::kCpuParallel, .threads = 4});
  auto rs = k_sca.Run();
  auto rp = k_par.Run();
  ASSERT_TRUE(rs.has_value()) << rs.error().Format();
  ASSERT_TRUE(rp.has_value()) << rp.error().Format();

  EXPECT_EQ(k_par.State(), k_sca.State())
      << "Parallel 4T vs scalar state mismatch when non-FF writers share FF target signals";
  EXPECT_EQ(rs->stdout_text, rp->stdout_text);
  EXPECT_EQ(k_sca.State().ReadEffective(q_serial)->ToU64().value_or(99u), 0u);
  EXPECT_EQ(k_par.State().ReadEffective(q_serial)->ToU64().value_or(99u), 0u);
  EXPECT_EQ(k_sca.State().ReadEffective(q_comb)->ToU64().value_or(99u), 0u);
  EXPECT_EQ(k_par.State().ReadEffective(q_comb)->ToU64().value_or(99u), 0u);
  EXPECT_EQ(k_sca.State().ReadEffective(q_inc)->ToU64().value_or(99u), 0u);
  EXPECT_EQ(k_par.State().ReadEffective(q_inc)->ToU64().value_or(99u), 0u);
}

}  // namespace
