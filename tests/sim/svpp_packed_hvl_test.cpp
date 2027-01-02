/// @file svpp_packed_hvl_test.cpp
/// @brief Unit, end-to-end SV, and memory/throughput benchmark tests for
///        packed 2-state `DynArraySlot` and `QueueSlot` storage (1/2/4/8 bytes
///        per element instead of boxed `HvlValue`).

#include <fmt/format.h>
#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <iostream>
#include <string>
#include <string_view>
#include <vector>

#include "svpp/base/logic4.hpp"
#include "svpp/frontend/lower.hpp"
#include "svpp/sim/crv_port.hpp"
#include "svpp/sim/hvl_heap.hpp"
#include "svpp/sim/kernel.hpp"

namespace {

using svpp::Logic4;
using svpp::sim::ConstraintSolver;
using svpp::sim::DpiArgVal;
using svpp::sim::DpiDispatcher;
using svpp::sim::DynArraySlot;
using svpp::sim::HvlHeap;
using svpp::sim::HvlValue;
using svpp::sim::Kernel;
using svpp::sim::PackedElemKind;
using svpp::sim::QueueSlot;
using svpp::sim::RunOptions;
using svpp::sim::SolveOutcome;
using svpp::sim::SolveRequest;
using svpp::sim::SolverSnapshotData;

uint32_t ReadSignalHandle(const Kernel& k, std::string_view name) {
  const auto& design = k.Design();
  for (size_t i = 0; i < design.signals.size(); ++i) {
    if (design.signals[i].name == name) {
      const auto v = k.State().ReadEffective(svpp::SignalId(static_cast<uint32_t>(i)));
      return v.has_value() ? static_cast<uint32_t>(v->ToU64().value_or(0)) : 0u;
    }
  }
  return 0u;
}

TEST(SvppPackedHvlTest, EligibilityAndPackedStrides) {
  using svpp::ir::HvlKind;
  using svpp::sim::ComputePackedElemKind;
  using svpp::sim::PackedElemStrideBytes;

  EXPECT_EQ(ComputePackedElemKind(1, false, false, false, HvlKind::kNone, false),
            PackedElemKind::kU8);
  EXPECT_EQ(ComputePackedElemKind(5, false, false, false, HvlKind::kNone, false),
            PackedElemKind::kU8);
  EXPECT_EQ(ComputePackedElemKind(8, false, false, false, HvlKind::kNone, false),
            PackedElemKind::kU8);
  EXPECT_EQ(ComputePackedElemKind(9, false, false, false, HvlKind::kNone, false),
            PackedElemKind::kU16);
  EXPECT_EQ(ComputePackedElemKind(16, false, false, false, HvlKind::kNone, false),
            PackedElemKind::kU16);
  EXPECT_EQ(ComputePackedElemKind(17, false, false, false, HvlKind::kNone, false),
            PackedElemKind::kU32);
  EXPECT_EQ(ComputePackedElemKind(32, false, false, false, HvlKind::kNone, false),
            PackedElemKind::kU32);
  EXPECT_EQ(ComputePackedElemKind(33, false, false, false, HvlKind::kNone, false),
            PackedElemKind::kU64);
  EXPECT_EQ(ComputePackedElemKind(64, false, false, false, HvlKind::kNone, false),
            PackedElemKind::kU64);

  EXPECT_EQ(PackedElemStrideBytes(PackedElemKind::kU8), 1u);
  EXPECT_EQ(PackedElemStrideBytes(PackedElemKind::kU16), 2u);
  EXPECT_EQ(PackedElemStrideBytes(PackedElemKind::kU32), 4u);
  EXPECT_EQ(PackedElemStrideBytes(PackedElemKind::kU64), 8u);
  EXPECT_EQ(PackedElemStrideBytes(PackedElemKind::kBoxed), sizeof(HvlValue));

  // Disqualified cases must remain kBoxed.
  EXPECT_EQ(ComputePackedElemKind(0, false, false, false, HvlKind::kNone, false),
            PackedElemKind::kBoxed);
  EXPECT_EQ(ComputePackedElemKind(65, false, false, false, HvlKind::kNone, false),
            PackedElemKind::kBoxed);
  EXPECT_EQ(ComputePackedElemKind(8, true, false, false, HvlKind::kNone, false),
            PackedElemKind::kBoxed);
  EXPECT_EQ(ComputePackedElemKind(64, false, true, false, HvlKind::kNone, false),
            PackedElemKind::kBoxed);
  EXPECT_EQ(ComputePackedElemKind(64, false, false, true, HvlKind::kNone, false),
            PackedElemKind::kBoxed);
  EXPECT_EQ(ComputePackedElemKind(64, false, false, false, HvlKind::kQueue, false),
            PackedElemKind::kBoxed);
  EXPECT_EQ(ComputePackedElemKind(64, false, false, false, HvlKind::kNone, true),
            PackedElemKind::kBoxed);
}

TEST(SvppPackedHvlTest, PackedTypesMaskingAndSignednessEndToEnd) {
  constexpr std::string_view kSv = R"sv(
    module top;
      byte b_arr[];
      shortint s_arr[];
      int i_arr[];
      longint l_arr[];
      bit [4:0] w5_arr[];
      byte b_q[$];
      int i_q[$];

      initial begin
        b_arr = new[3];
        b_arr[0] = -1;
        b_arr[1] = -128;
        b_arr[2] = 127;

        s_arr = new[2];
        s_arr[0] = -1;
        s_arr[1] = -32768;

        i_arr = new[2];
        i_arr[0] = -1;
        i_arr[1] = -100000;

        l_arr = new[2];
        l_arr[0] = -1;
        l_arr[1] = 64'h1234_5678_9abc_def0;

        w5_arr = new[2];
        w5_arr[0] = 8'hff;
        w5_arr[1] = 5'd19;

        b_q.push_back(-5);
        b_q.push_front(-1);
        i_q.push_back(-42);
        i_q.push_back(123456);

        $display("B=%0d,%0d,%0d", b_arr[0], b_arr[1], b_arr[2]);
        $display("S=%0d,%0d", s_arr[0], s_arr[1]);
        $display("I=%0d,%0d", i_arr[0], i_arr[1]);
        $display("L=%0d,%0h", l_arr[0], l_arr[1]);
        $display("W5=%0d,%0d", w5_arr[0], w5_arr[1]);
        $display("Q=%0d,%0d,%0d,%0d", b_q[0], b_q[1], i_q[0], i_q[1]);
        $finish;
      end
    endmodule
  )sv";

  auto design = svpp::frontend::CompileString("packed_types.sv", std::string(kSv));
  ASSERT_TRUE(design.has_value()) << design.error().Format();
  Kernel kernel(*design);
  auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text,
            "B=-1,-128,127\n"
            "S=-1,-32768\n"
            "I=-1,-100000\n"
            "L=-1,123456789abcdef0\n"
            "W5=31,19\n"
            "Q=-1,-5,-42,123456\n");

  const HvlHeap& heap = kernel.Heap();
  const auto* b_da = heap.GetDynArray(ReadSignalHandle(kernel, "b_arr"));
  const auto* s_da = heap.GetDynArray(ReadSignalHandle(kernel, "s_arr"));
  const auto* i_da = heap.GetDynArray(ReadSignalHandle(kernel, "i_arr"));
  const auto* l_da = heap.GetDynArray(ReadSignalHandle(kernel, "l_arr"));
  const auto* w5_da = heap.GetDynArray(ReadSignalHandle(kernel, "w5_arr"));
  const auto* b_q = heap.GetQueue(ReadSignalHandle(kernel, "b_q"));
  const auto* i_q = heap.GetQueue(ReadSignalHandle(kernel, "i_q"));

  ASSERT_NE(b_da, nullptr);
  ASSERT_NE(s_da, nullptr);
  ASSERT_NE(i_da, nullptr);
  ASSERT_NE(l_da, nullptr);
  ASSERT_NE(w5_da, nullptr);
  ASSERT_NE(b_q, nullptr);
  ASSERT_NE(i_q, nullptr);

  EXPECT_TRUE(b_da->IsPacked());
  EXPECT_EQ(b_da->PackedStrideBytes(), 1u);
  EXPECT_TRUE(s_da->IsPacked());
  EXPECT_EQ(s_da->PackedStrideBytes(), 2u);
  EXPECT_TRUE(i_da->IsPacked());
  EXPECT_EQ(i_da->PackedStrideBytes(), 4u);
  EXPECT_TRUE(l_da->IsPacked());
  EXPECT_EQ(l_da->PackedStrideBytes(), 8u);
  EXPECT_TRUE(w5_da->IsPacked());
  EXPECT_EQ(w5_da->PackedStrideBytes(), 1u);
  EXPECT_EQ(w5_da->GetU64(0), 31u);
  EXPECT_TRUE(b_q->IsPacked());
  EXPECT_EQ(b_q->PackedStrideBytes(), 1u);
  EXPECT_TRUE(i_q->IsPacked());
  EXPECT_EQ(i_q->PackedStrideBytes(), 4u);
}

TEST(SvppPackedHvlTest, BenchPacked2StateMemoryAndThroughput) {
  constexpr uint32_t kByteElems = 1'000'000u;
  constexpr uint32_t kIntQueueElems = 250'000u;
  constexpr uint64_t kFourMiB = 4u * 1024u * 1024u;

  HvlHeap heap;
  heap.SetMemoryCapBytes(kFourMiB);

  const auto t0 = std::chrono::steady_clock::now();

  const uint32_t da_h = heap.AllocDynArray(8u, false, false, kByteElems, false);
  ASSERT_NE(da_h, 0u);
  auto* da = heap.GetDynArray(da_h);
  ASSERT_NE(da, nullptr);
  EXPECT_TRUE(da->IsPacked());
  EXPECT_EQ(da->PackedStrideBytes(), 1u);
  EXPECT_EQ(da->ElemBytes(), kByteElems);

  uint64_t expected_byte_sum = 0u;
  for (uint32_t i = 0u; i < kByteElems; ++i) {
    const uint64_t v = (i * 17u + 3u) & 0xFFu;
    da->SetU64(i, v);
    expected_byte_sum += v;
  }
  uint64_t actual_byte_sum = 0u;
  for (uint32_t i = 0u; i < kByteElems; ++i) {
    actual_byte_sum += da->GetU64(i);
  }
  EXPECT_EQ(actual_byte_sum, expected_byte_sum);

  const uint32_t q_h = heap.AllocQueue(32u, true, false, 0u);
  ASSERT_NE(q_h, 0u);
  auto* q = heap.GetQueue(q_h);
  ASSERT_NE(q, nullptr);
  EXPECT_TRUE(q->IsPacked());
  EXPECT_EQ(q->PackedStrideBytes(), 4u);

  uint64_t expected_q_sum = 0u;
  for (uint32_t i = 0u; i < kIntQueueElems; ++i) {
    const uint64_t v = static_cast<uint64_t>(i * 3u + 1u);
    ASSERT_TRUE(heap.TryAccountBytes(q->PackedStrideBytes()));
    q->PushBack(HvlValue::FromLogic(Logic4::FromU64(32u, v, true)));
    expected_q_sum += v;
  }
  uint64_t actual_q_sum = 0u;
  for (uint32_t i = 0u; i < kIntQueueElems; ++i) {
    actual_q_sum += q->GetU64(i);
  }
  EXPECT_EQ(actual_q_sum, expected_q_sum);
  EXPECT_EQ(q->ElemBytes(), static_cast<uint64_t>(kIntQueueElems) * 4u);

  const auto t1 = std::chrono::steady_clock::now();
  const double elapsed_ms =
      std::chrono::duration<double, std::milli>(t1 - t0).count();

  // Boxed footprint would be (1,000,000 + 250,000) * 104B ~= 130 MB.
  // Packed footprint is ~1 MB + 1 MB = ~2 MB (well below 4 MB).
  EXPECT_LT(heap.EstimatedBytes(), kFourMiB);
  EXPECT_FALSE(heap.IsMemoryLimitExceeded());

  std::cout << fmt::format(
      "[PackedHvlBench] 1M byte[] + 250K int[$]: heap_estimated={} bytes (~{:.2f} MB vs "
      "~{:.1f} MB boxed), elapsed={:.2f} ms\n",
      heap.EstimatedBytes(), static_cast<double>(heap.EstimatedBytes()) / (1024.0 * 1024.0),
      static_cast<double>(kByteElems + kIntQueueElems) * sizeof(HvlValue) / (1024.0 * 1024.0),
      elapsed_ms);

  // Also verify end-to-end SV allocation of a 1,000,000-element `byte[]` under a strict 4 MB cap!
  constexpr std::string_view kSv = R"sv(
    module top;
      byte big_buf[];
      initial begin
        big_buf = new[1000000];
        big_buf[0] = 8'h5a;
        big_buf[999999] = 8'ha5;
        $display("BIG size=%0d first=%0h last=%0h", big_buf.size(), big_buf[0], big_buf[999999]);
        $finish;
      end
    endmodule
  )sv";
  auto design = svpp::frontend::CompileString("bench_1m_byte.sv", std::string(kSv));
  ASSERT_TRUE(design.has_value()) << design.error().Format();
  RunOptions opts;
  opts.max_mem_bytes_override = kFourMiB;
  Kernel kernel(*design, opts);
  auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text, "BIG size=1000000 first=5a last=a5\n");
  EXPECT_LT(kernel.Heap().EstimatedBytes(), kFourMiB);
  const auto* sv_da = kernel.Heap().GetDynArray(ReadSignalHandle(kernel, "big_buf"));
  ASSERT_NE(sv_da, nullptr);
  EXPECT_TRUE(sv_da->IsPacked());
  EXPECT_EQ(sv_da->PackedStrideBytes(), 1u);
}

TEST(SvppPackedHvlTest, TwoStateXZCoercionStaysPacked) {
  constexpr std::string_view kSv = R"sv(
    module top;
      bit [7:0] a[];
      bit [7:0] q[$];
      initial begin
        a = new[3];
        a[0] = 8'bxxxx_1010;
        a[1] = 8'bzzzz_0101;
        a[2] = 8'b10xz_xz01;
        q.push_back(8'bxxxx_1100);
        q.push_front(8'bzzzz_0011);
        $display("A=%02h,%02h,%02h Q=%02h,%02h", a[0], a[1], a[2], q[0], q[1]);
        $finish;
      end
    endmodule
  )sv";

  auto design = svpp::frontend::CompileString("coercion_2s.sv", std::string(kSv));
  ASSERT_TRUE(design.has_value()) << design.error().Format();
  Kernel kernel(*design);
  auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text, "A=0a,05,81 Q=03,0c\n");

  const auto* da = kernel.Heap().GetDynArray(ReadSignalHandle(kernel, "a"));
  const auto* q = kernel.Heap().GetQueue(ReadSignalHandle(kernel, "q"));
  ASSERT_NE(da, nullptr);
  ASSERT_NE(q, nullptr);
  EXPECT_TRUE(da->IsPacked());
  EXPECT_TRUE(q->IsPacked());
}

TEST(SvppPackedHvlTest, FourStateLogicStaysBoxedAndPreservesXZ) {
  constexpr std::string_view kSv = R"sv(
    module top;
      logic [7:0] a[];
      logic [7:0] q[$];
      initial begin
        a = new[3];
        a[0] = 8'bxxxx_1010;
        a[1] = 8'bzzzz_0101;
        q.push_back(8'b10xz_01xz);
        $display("A=%b,%b,%b Q=%b", a[0], a[1], a[2], q[0]);
        $finish;
      end
    endmodule
  )sv";

  auto design = svpp::frontend::CompileString("four_state_boxed.sv", std::string(kSv));
  ASSERT_TRUE(design.has_value()) << design.error().Format();
  Kernel kernel(*design);
  auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text, "A=xxxx1010,zzzz0101,xxxxxxxx Q=10xz01xz\n");

  const auto* da = kernel.Heap().GetDynArray(ReadSignalHandle(kernel, "a"));
  const auto* q = kernel.Heap().GetQueue(ReadSignalHandle(kernel, "q"));
  ASSERT_NE(da, nullptr);
  ASSERT_NE(q, nullptr);
  EXPECT_FALSE(da->IsPacked());
  EXPECT_EQ(da->GetPackedKind(), PackedElemKind::kBoxed);
  EXPECT_FALSE(q->IsPacked());
  EXPECT_EQ(q->GetPackedKind(), PackedElemKind::kBoxed);
}

TEST(SvppPackedHvlTest, QueueRefBindingAcrossShiftAndErase) {
  constexpr std::string_view kSv = R"sv(
    module top;
      int q[$];
      task automatic shift_and_update(ref int elem);
        q.push_front(5);
        elem = elem + 79;
      endtask

      task automatic detach_and_update(ref int elem);
        q.delete(2);
        elem = elem + 1;
        $display("DETACHED=%0d", elem);
      endtask

      initial begin
        q = '{10, 20, 30};
        shift_and_update(q[1]);
        $display("AFTER_SHIFT=%0d,%0d,%0d,%0d", q[0], q[1], q[2], q[3]);
        detach_and_update(q[2]);
        $display("AFTER_ERASE=%0d,%0d,%0d", q[0], q[1], q[2]);
        $finish;
      end
    endmodule
  )sv";

  auto design = svpp::frontend::CompileString("queue_ref.sv", std::string(kSv));
  ASSERT_TRUE(design.has_value()) << design.error().Format();
  Kernel kernel(*design);
  auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text,
            "AFTER_SHIFT=5,10,99,30\n"
            "DETACHED=100\n"
            "AFTER_ERASE=5,10,30\n");

  const auto* q = kernel.Heap().GetQueue(ReadSignalHandle(kernel, "q"));
  ASSERT_NE(q, nullptr);
  EXPECT_TRUE(q->IsPacked());
  EXPECT_EQ(q->PackedStrideBytes(), 4u);
}

TEST(SvppPackedHvlTest, ArrayMethodsSlicingAndInsideOnPacked) {
  constexpr std::string_view kSv = R"sv(
    module top;
      byte a[];
      int q[$];
      int sl[$];
      byte uq[$];
      byte fq[$];
      byte mn[$];
      byte mx[$];
      byte da_sl[];
      int hit1, hit2, sum_a;

      initial begin
        a = '{12, -5, 3, -1, 3, 0};
        sum_a = a.sum() with (int'(item));
        mn = a.min();
        mx = a.max();
        uq = a.unique();
        fq = a.find with (item > 0);
        hit1 = (-5 inside {a});
        hit2 = (99 inside {a});

        a.sort();
        da_sl = a[1:3];
        $display("SORT=%0d,%0d,%0d,%0d,%0d,%0d", a[0], a[1], a[2], a[3], a[4], a[5]);
        $display("DASL=%0d,%0d,%0d", da_sl[0], da_sl[1], da_sl[2]);
        a.rsort();
        $display("RSORT=%0d,%0d,%0d,%0d,%0d,%0d", a[0], a[1], a[2], a[3], a[4], a[5]);
        a.reverse();
        $display("REV=%0d,%0d", a[0], a[5]);

        q = '{40, 10, 30, 20};
        q.sort();
        sl = q[1:2];
        $display("STATS sum=%0d min=%0d max=%0d uq=%0d fq=%0d hit=%0d,%0d qsl=%0d,%0d",
                 sum_a, mn[0], mx[0], uq.size(), fq.size(), hit1, hit2, sl[0], sl[1]);
        $finish;
      end
    endmodule
  )sv";

  auto design = svpp::frontend::CompileString("array_methods_packed.sv", std::string(kSv));
  ASSERT_TRUE(design.has_value()) << design.error().Format();
  Kernel kernel(*design);
  auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text,
            "SORT=-5,-1,0,3,3,12\n"
            "DASL=-1,0,3\n"
            "RSORT=12,3,3,0,-1,-5\n"
            "REV=-5,12\n"
            "STATS sum=12 min=-5 max=12 uq=5 fq=3 hit=1,0 qsl=20,30\n");

  const auto* da = kernel.Heap().GetDynArray(ReadSignalHandle(kernel, "a"));
  const auto* q = kernel.Heap().GetQueue(ReadSignalHandle(kernel, "q"));
  ASSERT_NE(da, nullptr);
  ASSERT_NE(q, nullptr);
  EXPECT_TRUE(da->IsPacked());
  EXPECT_TRUE(q->IsPacked());
}

TEST(SvppPackedHvlTest, CrvForeachUniqueOnPackedContainers) {
  struct MockArraySolver final : ConstraintSolver {
    std::vector<SolveOutcome> unsat;
    size_t saw_data_elems = 0u;
    size_t saw_q_elems = 0u;

    std::string_view BackendName() const noexcept override { return "mock-packed"; }
    svpp::Status RegisterClass(const svpp::ir::ConstraintClassIR&) noexcept override {
      return svpp::OkStatus();
    }
    svpp::Result<SolveOutcome> Solve(const SolveRequest& req) noexcept override {
      SolveOutcome out;
      out.sat = true;
      if (const auto it = req.array_values.find("data"); it != req.array_values.end()) {
        saw_data_elems = it->second.size();
        std::vector<Logic4> solved;
        for (size_t i = 0; i < it->second.size(); ++i) {
          solved.push_back(Logic4::FromI64(8u, static_cast<int64_t>(10 + i * 3), true));
        }
        out.array_assignments.emplace("data", std::move(solved));
      }
      if (const auto it = req.array_values.find("q"); it != req.array_values.end()) {
        saw_q_elems = it->second.size();
        std::vector<Logic4> solved;
        for (size_t i = 0; i < it->second.size(); ++i) {
          solved.push_back(Logic4::FromI64(32u, static_cast<int64_t>(100 + i * 7), true));
        }
        out.array_assignments.emplace("q", std::move(solved));
      }
      return out;
    }
    void SetSeed(uint32_t) noexcept override {}
    void ResetObjectState(svpp::ObjectId) noexcept override {}
    std::shared_ptr<const SolverSnapshotData> CaptureSnapshot() const noexcept override {
      return nullptr;
    }
    void RestoreSnapshot(const std::shared_ptr<const SolverSnapshotData>&) noexcept override {}
    const std::vector<SolveOutcome>& RecentUnsatDiagnostics() const noexcept override {
      return unsat;
    }
  };

  constexpr std::string_view kSv = R"sv(
    module top;
      class Packet;
        rand byte data[];
        rand int q[$];
        constraint c_uniq {
          unique { data };
          foreach (data[i]) data[i] > 0;
          foreach (q[i]) q[i] >= 100;
        }
      endclass

      Packet p;
      initial begin
        p = new();
        p.data = new[4];
        p.q = '{1, 2, 3};
        if (p.randomize()) begin
          $display("CRV data=%0d,%0d,%0d,%0d q=%0d,%0d,%0d",
                   p.data[0], p.data[1], p.data[2], p.data[3], p.q[0], p.q[1], p.q[2]);
        end
        $finish;
      end
    endmodule
  )sv";

  svpp::frontend::CompileOptions copts;
  copts.features.enable_crv = true;
  auto design = svpp::frontend::CompileString("crv_packed.sv", std::string(kSv), copts);
  ASSERT_TRUE(design.has_value()) << design.error().Format();
  Kernel kernel(*design);
  MockArraySolver solver;
  kernel.SetConstraintSolver(&solver);
  auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(solver.saw_data_elems, 4u);
  EXPECT_EQ(solver.saw_q_elems, 3u);
  EXPECT_EQ(res->stdout_text, "CRV data=10,13,16,19 q=100,107,114\n");
}

TEST(SvppPackedHvlTest, DpiOpenArrayInputOutputInoutOnPackedDynArray) {
  struct OpenArrayDpi final : DpiDispatcher {
    svpp::Result<DpiArgVal> CallImport(const svpp::ir::SimSubprogram& sub, std::string_view,
                                       std::vector<DpiArgVal>& args) override {
      if (sub.dpi_c_name == "dpi_sum_bytes" && args.size() == 1u && args[0].is_open_array) {
        int64_t sum = 0;
        for (const Logic4& el : args[0].open_array.elements) {
          sum += static_cast<int64_t>(el.Resize(64, el.IsSigned()).ToU64().value_or(0));
        }
        return DpiArgVal{.bits = Logic4::FromI64(32, sum, true)};
      }
      if (sub.dpi_c_name == "dpi_fill_out" && args.size() == 1u && args[0].is_open_array) {
        auto& elems = args[0].open_array.elements;
        for (size_t i = 0; i < elems.size(); ++i) {
          elems[i] = Logic4::FromI64(32, static_cast<int64_t>((i + 1) * 11), true);
        }
        return DpiArgVal{};
      }
      if (sub.dpi_c_name == "dpi_double_inout" && args.size() == 1u && args[0].is_open_array) {
        auto& elems = args[0].open_array.elements;
        for (Logic4& el : elems) {
          const auto v = static_cast<int64_t>(el.Resize(64, el.IsSigned()).ToU64().value_or(0));
          el = Logic4::FromI64(32, v * 2, true);
        }
        return DpiArgVal{};
      }
      return DpiArgVal{};
    }
  };

  constexpr std::string_view kSv = R"sv(
    module top;
      import "DPI-C" function int dpi_sum_bytes(input byte a[]);
      import "DPI-C" function void dpi_fill_out(output int b[]);
      import "DPI-C" function void dpi_double_inout(inout int c[]);

      byte in_arr[];
      int out_arr[];
      int io_arr[];
      int s;

      initial begin
        in_arr = '{10, -3, 5, 8};
        s = dpi_sum_bytes(in_arr);
        out_arr = new[3];
        dpi_fill_out(out_arr);
        io_arr = '{2, -4, 7};
        dpi_double_inout(io_arr);
        $display("DPI s=%0d out=%0d,%0d,%0d io=%0d,%0d,%0d",
                 s, out_arr[0], out_arr[1], out_arr[2], io_arr[0], io_arr[1], io_arr[2]);
        $finish;
      end
    endmodule
  )sv";

  auto design = svpp::frontend::CompileString("dpi_packed.sv", std::string(kSv));
  ASSERT_TRUE(design.has_value()) << design.error().Format();
  Kernel kernel(*design);
  OpenArrayDpi dpi;
  kernel.SetDpiDispatcher(&dpi);
  auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text, "DPI s=20 out=11,22,33 io=4,-8,14\n");

  const auto* in_da = kernel.Heap().GetDynArray(ReadSignalHandle(kernel, "in_arr"));
  const auto* out_da = kernel.Heap().GetDynArray(ReadSignalHandle(kernel, "out_arr"));
  const auto* io_da = kernel.Heap().GetDynArray(ReadSignalHandle(kernel, "io_arr"));
  ASSERT_NE(in_da, nullptr);
  ASSERT_NE(out_da, nullptr);
  ASSERT_NE(io_da, nullptr);
  EXPECT_TRUE(in_da->IsPacked());
  EXPECT_TRUE(out_da->IsPacked());
  EXPECT_TRUE(io_da->IsPacked());
}

TEST(SvppPackedHvlTest, GcSurvivalAndReclamationOfPackedContainers) {
  constexpr std::string_view kSv = R"sv(
    module top;
      byte live_arr[];
      byte scratch[];
      initial begin
        live_arr = new[1024];
        live_arr[0] = 77;
        live_arr[1023] = -12;
        for (int i = 0; i < 16; ++i) begin
          scratch = new[4096];
          scratch[0] = i;
        end
        scratch.delete();
        #1;
        $display("GC_SURVIVED=%0d,%0d", live_arr[0], live_arr[1023]);
        $finish;
      end
    endmodule
  )sv";

  auto design = svpp::frontend::CompileString("gc_packed.sv", std::string(kSv));
  ASSERT_TRUE(design.has_value()) << design.error().Format();
  Kernel kernel(*design);
  auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text, "GC_SURVIVED=77,-12\n");

  const uint64_t before_gc = kernel.Heap().EstimatedBytes();
  const auto stats = kernel.CollectGarbage();
  const uint64_t after_gc = kernel.Heap().EstimatedBytes();
  EXPECT_LE(after_gc, before_gc);
  EXPECT_GT(stats.reclaimed_containers, 0u);

  const auto* live_da = kernel.Heap().GetDynArray(ReadSignalHandle(kernel, "live_arr"));
  ASSERT_NE(live_da, nullptr);
  EXPECT_TRUE(live_da->IsPacked());
  EXPECT_EQ(live_da->Size(), 1024u);
  EXPECT_EQ(live_da->Get(0).bits.Resize(32, true).ToU64().value_or(0), 77u);
  EXPECT_EQ(static_cast<int8_t>(live_da->GetU64(1023)), -12);
}

TEST(SvppPackedHvlTest, CheckpointSaveAndRestoreRePacksTwoStateContainers) {
  constexpr std::string_view kSv = R"sv(
    module top;
      byte b_arr[];
      bit [4:0] w5_arr[];
      int q[$];
      logic [7:0] l_arr[];

      initial begin
        b_arr = '{-1, 42, -128};
        w5_arr = '{5'd31, 5'd7};
        q = '{100, -200, 300};
        l_arr = new[2];
        l_arr[0] = 8'bxxxx_1010;
        l_arr[1] = 8'bzzzz_0101;
        #5;
        $display("CKPT B=%0d,%0d,%0d W5=%0d,%0d Q=%0d,%0d,%0d L=%b,%b",
                 b_arr[0], b_arr[1], b_arr[2], w5_arr[0], w5_arr[1],
                 q[0], q[1], q[2], l_arr[0], l_arr[1]);
        $finish;
      end
    endmodule
  )sv";

  auto design = svpp::frontend::CompileString("ckpt_packed.sv", std::string(kSv));
  ASSERT_TRUE(design.has_value()) << design.error().Format();

  const std::filesystem::path ckpt_path =
      std::filesystem::temp_directory_path() / "svpp_packed_hvl_ckpt_test.bin";
  std::error_code ec;
  std::filesystem::remove(ckpt_path, ec);

  uint64_t saved_bytes = 0u;
  {
    Kernel k1(*design);
    auto r1 = k1.RunUntil(2u);
    ASSERT_TRUE(r1.has_value()) << r1.error().Format();
    saved_bytes = k1.Heap().EstimatedBytes();
    auto st = k1.SaveCheckpoint(ckpt_path);
    ASSERT_TRUE(st.has_value()) << st.error().Format();
  }

  Kernel k2(*design);
  auto load_st = k2.LoadCheckpoint(ckpt_path);
  std::filesystem::remove(ckpt_path, ec);
  ASSERT_TRUE(load_st.has_value()) << load_st.error().Format();

  EXPECT_EQ(k2.Heap().EstimatedBytes(), saved_bytes);

  const auto* b_da = k2.Heap().GetDynArray(ReadSignalHandle(k2, "b_arr"));
  const auto* w5_da = k2.Heap().GetDynArray(ReadSignalHandle(k2, "w5_arr"));
  const auto* q = k2.Heap().GetQueue(ReadSignalHandle(k2, "q"));
  const auto* l_da = k2.Heap().GetDynArray(ReadSignalHandle(k2, "l_arr"));
  ASSERT_NE(b_da, nullptr);
  ASSERT_NE(w5_da, nullptr);
  ASSERT_NE(q, nullptr);
  ASSERT_NE(l_da, nullptr);
  EXPECT_TRUE(b_da->IsPacked());
  EXPECT_EQ(b_da->PackedStrideBytes(), 1u);
  EXPECT_TRUE(w5_da->IsPacked());
  EXPECT_EQ(w5_da->PackedStrideBytes(), 1u);
  EXPECT_TRUE(q->IsPacked());
  EXPECT_EQ(q->PackedStrideBytes(), 4u);
  EXPECT_FALSE(l_da->IsPacked());

  auto r2 = k2.Run();
  ASSERT_TRUE(r2.has_value()) << r2.error().Format();
  EXPECT_EQ(r2->stdout_text,
            "CKPT B=-1,42,-128 W5=31,7 Q=100,-200,300 L=xxxx1010,zzzz0101\n");
}

TEST(SvppPackedHvlTest, StructQueuePreservesFourStateXZ) {
  constexpr std::string_view kSv = R"sv(
    module top;
      struct { logic [7:0] q[$]; } s;
      initial begin
        s.q.push_back(8'bxxxx_1010);
        s.q.push_back(8'bzzzz_0101);
        $display("SQ=%b,%b", s.q[0], s.q[1]);
        $finish;
      end
    endmodule
  )sv";

  auto design = svpp::frontend::CompileString("struct_queue_4s.sv", std::string(kSv));
  ASSERT_TRUE(design.has_value()) << design.error().Format();
  Kernel kernel(*design);
  auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text, "SQ=xxxx1010,zzzz0101\n");
}

TEST(SvppPackedHvlTest, StructDynArrayWithKnownDefaultPreservesFourStateXZ) {
  constexpr std::string_view kSv = R"sv(
    module top;
      typedef struct { logic [7:0] a = 8'h55; } s_t;
      s_t arr[];
      initial begin
        automatic s_t larr[] = new[2];
        arr = new[2];
        arr[0].a = 8'bxxxx_1010;
        larr[0].a = 8'bzzzz_0101;
        $display("SD=%b,%02h L=%b,%02h", arr[0].a, arr[1].a, larr[0].a, larr[1].a);
        $finish;
      end
    endmodule
  )sv";

  auto design = svpp::frontend::CompileString("struct_da_default_4s.sv", std::string(kSv));
  ASSERT_TRUE(design.has_value()) << design.error().Format();
  Kernel kernel(*design);
  auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text, "SD=xxxx1010,55 L=zzzz0101,55\n");

  const auto* da = kernel.Heap().GetDynArray(ReadSignalHandle(kernel, "arr"));
  ASSERT_NE(da, nullptr);
  EXPECT_FALSE(da->IsPacked());
  EXPECT_EQ(da->GetPackedKind(), PackedElemKind::kBoxed);
}

TEST(SvppPackedHvlTest, ClassRandLogicQueuePreservesFourStateXZ) {
  struct MockLogicQueueSolver final : ConstraintSolver {
    std::vector<SolveOutcome> unsat;
    std::string_view BackendName() const noexcept override { return "mock-logic-q"; }
    svpp::Status RegisterClass(const svpp::ir::ConstraintClassIR&) noexcept override {
      return svpp::OkStatus();
    }
    svpp::Result<SolveOutcome> Solve(const SolveRequest&) noexcept override {
      SolveOutcome out;
      out.sat = true;
      out.array_assignments.emplace(
          "q", std::vector<Logic4>{Logic4::FromU64(8u, 0x11u, false),
                                   Logic4::FromU64(8u, 0x22u, false)});
      out.array_assignments.emplace(
          "da", std::vector<Logic4>{Logic4::FromU64(8u, 0x33u, false),
                                    Logic4::FromU64(8u, 0x44u, false)});
      return out;
    }
    void SetSeed(uint32_t) noexcept override {}
    void ResetObjectState(svpp::ObjectId) noexcept override {}
    std::shared_ptr<const SolverSnapshotData> CaptureSnapshot() const noexcept override {
      return nullptr;
    }
    void RestoreSnapshot(const std::shared_ptr<const SolverSnapshotData>&) noexcept override {}
    const std::vector<SolveOutcome>& RecentUnsatDiagnostics() const noexcept override {
      return unsat;
    }
  };

  constexpr std::string_view kSv = R"sv(
    module top;
      class C;
        rand logic [7:0] q[$];
        rand logic [7:0] da[];
        constraint c_sz {
          q.size() == 2;
          da.size() == 2;
        }
      endclass

      C c;
      initial begin
        c = new();
        if (c.randomize()) begin
          c.q[0] = 8'bxxxx_1010;
          c.da[0] = 8'bzzzz_0101;
          $display("RAND4S q=%b,%02h da=%b,%02h", c.q[0], c.q[1], c.da[0], c.da[1]);
        end
        $finish;
      end
    endmodule
  )sv";

  svpp::frontend::CompileOptions copts;
  copts.features.enable_crv = true;
  auto design = svpp::frontend::CompileString("class_rand_logic_q.sv", std::string(kSv), copts);
  ASSERT_TRUE(design.has_value()) << design.error().Format();
  Kernel kernel(*design);
  MockLogicQueueSolver solver;
  kernel.SetConstraintSolver(&solver);
  auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text, "RAND4S q=xxxx1010,22 da=zzzz0101,44\n");
}

TEST(SvppPackedHvlTest, PackedDemotionUpdatesHeapEstimatedBytesAccurately) {
  HvlHeap heap;
  EXPECT_EQ(heap.EstimatedBytes(), 0u);

  // 1. Packed QueueSlot (kU32) demoted via InitPackedStorage() when metadata becomes handle-bearing.
  const uint32_t qh = heap.AllocQueue(32u, true, false, 0u);
  ASSERT_NE(qh, 0u);
  auto* q = heap.GetQueue(qh);
  ASSERT_NE(q, nullptr);
  ASSERT_TRUE(q->IsPacked());
  for (uint32_t i = 0u; i < 8u; ++i) {
    const HvlValue v = HvlValue::FromLogic(Logic4::FromU64(32u, i, true));
    ASSERT_TRUE(heap.TryAccountBytes(q->PushDeltaBytes(v)));
    q->PushBack(v);
  }
  EXPECT_EQ(q->ElemBytes(), 8u * 4u);
  EXPECT_EQ(heap.EstimatedBytes(), sizeof(QueueSlot) + 8u * 4u);

  q->elem_is_handle = true;
  q->elem_width = 64u;
  ASSERT_NE(q->ExpectedPackedKind(), q->GetPackedKind());
  const uint64_t old_q_b = q->ElemBytes();
  q->InitPackedStorage();
  ASSERT_FALSE(q->IsPacked());
  ASSERT_TRUE(heap.AdjustSlotBytes(old_q_b, q->ElemBytes()));
  EXPECT_EQ(q->ElemBytes(), 8u * sizeof(HvlValue));
  EXPECT_EQ(heap.EstimatedBytes(), sizeof(QueueSlot) + q->ElemBytes());

  // 2. Packed QueueSlot (kU8) demoted via PushBack(string) using PushDeltaBytes().
  const uint32_t qh2 = heap.AllocQueue(8u, false, false, 0u);
  ASSERT_NE(qh2, 0u);
  q = heap.GetQueue(qh);
  ASSERT_NE(q, nullptr);
  auto* q2 = heap.GetQueue(qh2);
  ASSERT_NE(q2, nullptr);
  ASSERT_TRUE(q2->IsPacked());
  for (uint32_t i = 0u; i < 4u; ++i) {
    const HvlValue v = HvlValue::FromLogic(Logic4::FromU64(8u, i, false));
    ASSERT_TRUE(heap.TryAccountBytes(q2->PushDeltaBytes(v)));
    q2->PushBack(v);
  }
  const HvlValue str_val = HvlValue::FromString("demote_me");
  ASSERT_TRUE(heap.TryAccountBytes(q2->PushDeltaBytes(str_val)));
  q2->PushBack(str_val);
  ASSERT_FALSE(q2->IsPacked());
  const uint64_t after_q2 = 2u * sizeof(QueueSlot) + q->ElemBytes() + q2->ElemBytes();
  EXPECT_EQ(heap.EstimatedBytes(), after_q2);

  // 3. Packed DynArraySlot (kU16) demoted via Set(string) using SetBytesTransition().
  const uint32_t dh = heap.AllocDynArray(16u, false, false, 6u, false);
  ASSERT_NE(dh, 0u);
  auto* da = heap.GetDynArray(dh);
  ASSERT_NE(da, nullptr);
  ASSERT_TRUE(da->IsPacked());
  EXPECT_EQ(heap.EstimatedBytes(), after_q2 + sizeof(DynArraySlot) + 6u * 2u);
  const HvlValue da_str = HvlValue::FromString("boxed_elem");
  const auto [da_old_b, da_new_b] = da->SetBytesTransition(2u, da_str);
  ASSERT_TRUE(heap.AdjustSlotBytes(da_old_b, da_new_b));
  da->Set(2u, da_str);
  ASSERT_FALSE(da->IsPacked());
  EXPECT_EQ(heap.EstimatedBytes(), after_q2 + sizeof(DynArraySlot) + da->ElemBytes());

  // 4. Clearing q and GC-sweeping all slots must return EstimatedBytes() to exactly 0.
  heap.ReleaseBytes(q->ElemBytes());
  q->Clear();
  EXPECT_EQ(heap.EstimatedBytes(),
            2u * sizeof(QueueSlot) + q2->ElemBytes() + sizeof(DynArraySlot) + da->ElemBytes());

  heap.SweepUnmarked({}, {}, {}, {});
  EXPECT_EQ(heap.EstimatedBytes(), 0u);
}

TEST(SvppPackedHvlTest, HeapByteBudgetTenThousandTinyQueues) {
  constexpr uint32_t kNumQueues = 10'000u;
  constexpr uint32_t kBytesPerQueue = 4u;
  constexpr uint64_t kMaxTotalCapacityBytes = 160u * 1024u;

  HvlHeap heap;
  std::vector<uint32_t> handles;
  handles.reserve(kNumQueues);

  for (uint32_t i = 0u; i < kNumQueues; ++i) {
    const uint32_t qh = heap.AllocQueue(8u, false, false, 0u);
    ASSERT_NE(qh, 0u);
    handles.push_back(qh);
    auto* q = heap.GetQueue(qh);
    ASSERT_NE(q, nullptr);
    ASSERT_TRUE(q->IsPacked());
    ASSERT_EQ(q->CapacityBytes(), 0u);  // Zero heap allocation before first push.
    for (uint32_t b = 0u; b < kBytesPerQueue; ++b) {
      ASSERT_TRUE(heap.TryAccountBytes(q->PackedStrideBytes()));
      q->PushBackU64((i + b * 37u) & 0xFFu);
    }
  }

  uint64_t total_elem_bytes = 0u;
  uint64_t total_cap_bytes = 0u;
  for (uint32_t i = 0u; i < kNumQueues; ++i) {
    auto* q = heap.GetQueue(handles[i]);
    ASSERT_NE(q, nullptr);
    EXPECT_TRUE(q->IsPacked());
    EXPECT_EQ(q->PackedStrideBytes(), 1u);
    EXPECT_EQ(q->Size(), kBytesPerQueue);
    EXPECT_EQ(q->ElemBytes(), kBytesPerQueue);
    total_elem_bytes += q->ElemBytes();
    total_cap_bytes += q->CapacityBytes();
    for (uint32_t b = 0u; b < kBytesPerQueue; ++b) {
      EXPECT_EQ(q->GetU64(b), (i + b * 37u) & 0xFFu);
    }
  }

  EXPECT_EQ(total_elem_bytes, static_cast<uint64_t>(kNumQueues) * kBytesPerQueue);
  EXPECT_LE(total_cap_bytes, 2u * total_elem_bytes);
  EXPECT_LE(total_cap_bytes, kMaxTotalCapacityBytes);
  EXPECT_EQ(heap.EstimatedBytes(),
            static_cast<uint64_t>(kNumQueues) * sizeof(QueueSlot) + total_elem_bytes);

  // Pop front/back via unboxed APIs and sweep to verify exact byte-accounting closure.
  for (uint32_t i = 0u; i < kNumQueues; ++i) {
    auto* q = heap.GetQueue(handles[i]);
    EXPECT_EQ(q->PopFrontU64(), i & 0xFFu);
    heap.ReleaseBytes(q->PackedStrideBytes());
    EXPECT_EQ(q->PopBackU64(), (i + 3u * 37u) & 0xFFu);
    heap.ReleaseBytes(q->PackedStrideBytes());
  }
  heap.SweepUnmarked({}, {}, {}, {});
  EXPECT_EQ(heap.EstimatedBytes(), 0u);
}

TEST(SvppPackedHvlTest, HeapByteBudgetOneMiBByteArrayStreamingAndConcat) {
  constexpr uint32_t kOneMiB = 1'048'576u;
  constexpr uint64_t kCapBytes = 8u * 1024u * 1024u;
  constexpr std::string_view kSv = R"sv(
    module top;
      byte src_arr[];
      byte copy_arr[];
      byte q[$];
      byte lit_arr[];

      initial begin
        src_arr = new[1048576];
        src_arr[0] = 8'h12;
        src_arr[524288] = 8'h34;
        src_arr[1048575] = 8'h56;

        copy_arr = new[1048576](src_arr);
        q = {src_arr, 8'h78};
        lit_arr = '{8'h11, 8'h22, 8'h33, 8'h44};

        $display("MIB copy=%02h,%02h,%02h qsz=%0d q=%02h,%02h lit=%02h,%02h",
                 copy_arr[0], copy_arr[524288], copy_arr[1048575],
                 q.size(), q[0], q[1048576], lit_arr[0], lit_arr[3]);
        $finish;
      end
    endmodule
  )sv";

  auto design = svpp::frontend::CompileString("mib_packed_stream.sv", std::string(kSv));
  ASSERT_TRUE(design.has_value()) << design.error().Format();
  RunOptions opts;
  opts.max_mem_bytes_override = kCapBytes;
  Kernel kernel(*design, opts);
  auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text, "MIB copy=12,34,56 qsz=1048577 q=12,78 lit=11,44\n");

  const HvlHeap& heap = kernel.Heap();
  const auto* src_da = heap.GetDynArray(ReadSignalHandle(kernel, "src_arr"));
  const auto* copy_da = heap.GetDynArray(ReadSignalHandle(kernel, "copy_arr"));
  const auto* q = heap.GetQueue(ReadSignalHandle(kernel, "q"));
  const auto* lit_da = heap.GetDynArray(ReadSignalHandle(kernel, "lit_arr"));
  ASSERT_NE(src_da, nullptr);
  ASSERT_NE(copy_da, nullptr);
  ASSERT_NE(q, nullptr);
  ASSERT_NE(lit_da, nullptr);

  EXPECT_TRUE(src_da->IsPacked());
  EXPECT_TRUE(copy_da->IsPacked());
  EXPECT_TRUE(q->IsPacked());
  EXPECT_TRUE(lit_da->IsPacked());
  EXPECT_EQ(src_da->PackedStrideBytes(), 1u);
  EXPECT_LE(src_da->ElemBytes(), 2u * static_cast<uint64_t>(kOneMiB));
  EXPECT_LE(copy_da->ElemBytes(), 2u * static_cast<uint64_t>(kOneMiB));
  EXPECT_LE(q->ElemBytes(), 2u * static_cast<uint64_t>(kOneMiB));
  EXPECT_LT(heap.EstimatedBytes(), kCapBytes);
  EXPECT_FALSE(heap.IsMemoryLimitExceeded());
}

TEST(SvppPackedHvlTest, TwoStatePackedStructNewStaysPackedFourStateStaysBoxed) {
  constexpr std::string_view kSv = R"sv(
    module top;
      typedef struct packed {
        bit [7:0] tag;
        bit [23:0] data;
      } pkt2_t;

      typedef struct {
        bit [7:0] a = 8'h55;
        bit [7:0] b = 8'haa;
      } def2_t;

      typedef struct packed {
        logic [7:0] tag;
        bit [23:0] data;
      } pkt4_t;

      pkt2_t arr2[];
      def2_t def_arr[];
      pkt4_t arr4[];

      initial begin
        arr2 = new[1024];
        arr2[0] = '{tag: 8'hA5, data: 24'h123456};
        arr2[1023] = '{tag: 8'h5A, data: 24'hABCDEF};

        def_arr = new[64];
        def_arr[1].a = 8'h77;

        arr4 = new[16];
        arr4[0].tag = 8'bxxxx_1010;
        arr4[0].data = 24'h000042;

        $display("P2=%02h:%06h,%02h:%06h DEF=%02h:%02h,%02h:%02h P4=%b:%06h",
                 arr2[0].tag, arr2[0].data, arr2[1023].tag, arr2[1023].data,
                 def_arr[0].a, def_arr[0].b, def_arr[1].a, def_arr[1].b,
                 arr4[0].tag, arr4[0].data);
        $finish;
      end
    endmodule
  )sv";

  auto design = svpp::frontend::CompileString("struct_new_packed.sv", std::string(kSv));
  ASSERT_TRUE(design.has_value()) << design.error().Format();
  Kernel kernel(*design);
  auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text,
            "P2=a5:123456,5a:abcdef DEF=55:aa,77:aa P4=xxxx1010:000042\n");

  const HvlHeap& heap = kernel.Heap();
  const auto* da2 = heap.GetDynArray(ReadSignalHandle(kernel, "arr2"));
  const auto* da_def = heap.GetDynArray(ReadSignalHandle(kernel, "def_arr"));
  const auto* da4 = heap.GetDynArray(ReadSignalHandle(kernel, "arr4"));
  ASSERT_NE(da2, nullptr);
  ASSERT_NE(da_def, nullptr);
  ASSERT_NE(da4, nullptr);

  EXPECT_TRUE(da2->IsPacked());
  EXPECT_EQ(da2->PackedStrideBytes(), 4u);
  EXPECT_EQ(da2->ElemBytes(), 1024u * 4u);

  EXPECT_TRUE(da_def->IsPacked());
  EXPECT_EQ(da_def->PackedStrideBytes(), 2u);
  EXPECT_EQ(da_def->ElemBytes(), 64u * 2u);

  EXPECT_FALSE(da4->IsPacked());
  EXPECT_EQ(da4->GetPackedKind(), PackedElemKind::kBoxed);
}

TEST(SvppPackedHvlTest, DemotionBugRegressionsStayPacked) {
  constexpr std::string_view kSv = R"sv(
    module top;
      struct { bit [7:0] q[$]; } s2;
      struct { logic [7:0] q[$]; } s4;
      bit [7:0] slice_q[$];
      bit [7:0] lazy_sig_q[$];

      class Holder;
        bit [15:0] mq[$];
      endclass

      Holder h_obj;

      initial begin
        automatic bit [7:0] lq[$];
        s2.q.push_back(8'h42);
        s2.q.push_back(8'h99);
        s2.q[0][3:0] = 4'hA;

        s4.q.push_back(8'bxxxx_1010);

        slice_q.push_back(8'h50);
        slice_q[0][3:0] = 4'hA;

        lazy_sig_q[0] = 8'h3C;
        lq.push_back(8'h7E);
        lq[0][3:0] = 4'h1;

        h_obj = new();
        h_obj.mq.push_back(16'hBEEF);
        h_obj.mq[0][7:0] = 8'h42;

        $display("S2=%02h,%02h S4=%b SL=%02h SIG=%02h LOC=%02h OBJ=%04h",
                 s2.q[0], s2.q[1], s4.q[0], slice_q[0], lazy_sig_q[0], lq[0], h_obj.mq[0]);
        $finish;
      end
    endmodule
  )sv";

  auto design = svpp::frontend::CompileString("demotion_regressions.sv", std::string(kSv));
  ASSERT_TRUE(design.has_value()) << design.error().Format();
  Kernel kernel(*design);
  auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text,
            "S2=4a,99 S4=xxxx1010 SL=5a SIG=3c LOC=71 OBJ=be42\n");

  const HvlHeap& heap = kernel.Heap();
  const auto* slice_q = heap.GetQueue(ReadSignalHandle(kernel, "slice_q"));
  const auto* lazy_sig_q = heap.GetQueue(ReadSignalHandle(kernel, "lazy_sig_q"));
  ASSERT_NE(slice_q, nullptr);
  ASSERT_NE(lazy_sig_q, nullptr);
  EXPECT_TRUE(slice_q->IsPacked());
  EXPECT_EQ(slice_q->PackedStrideBytes(), 1u);
  EXPECT_TRUE(lazy_sig_q->IsPacked());
  EXPECT_EQ(lazy_sig_q->PackedStrideBytes(), 1u);

  // Verify struct `s2.q` stayed packed and `s4.q` stayed 4-state boxed.
  const uint32_t s2_h = ReadSignalHandle(kernel, "s2");
  const auto* s2_q = heap.GetQueue(s2_h);
  ASSERT_NE(s2_q, nullptr);
  EXPECT_TRUE(s2_q->IsPacked());
  EXPECT_EQ(s2_q->PackedStrideBytes(), 1u);

  const uint32_t s4_h = ReadSignalHandle(kernel, "s4");
  const auto* s4_q = heap.GetQueue(s4_h);
  ASSERT_NE(s4_q, nullptr);
  EXPECT_FALSE(s4_q->IsPacked());

  // Verify class member queue `h_obj.mq` stayed packed (kU16).
  const auto* obj = heap.GetObject(svpp::ObjectId(ReadSignalHandle(kernel, "h_obj")));
  ASSERT_NE(obj, nullptr);
  ASSERT_FALSE(obj->fields.empty());
  const auto* mq = heap.GetQueue(obj->fields[0].AsHandle());
  ASSERT_NE(mq, nullptr);
  EXPECT_TRUE(mq->IsPacked());
  EXPECT_EQ(mq->PackedStrideBytes(), 2u);
}

TEST(SvppPackedHvlTest, RingBufferWrapAroundStressAndCheckpointParity) {
  auto stress_ring = []<typename T>() {
    svpp::sim::PackedRingBuf<T> ring;
    std::deque<T> model;
    uint64_t rng = 0x517CC1B727220A95ULL ^ sizeof(T);
    auto next_u64 = [&]() -> uint64_t {
      rng ^= rng >> 12u;
      rng ^= rng << 25u;
      rng ^= rng >> 27u;
      return rng * 0x2545F4914F6CDD1DULL;
    };

    for (int step = 0; step < 2500; ++step) {
      const uint64_t op = next_u64() % 10u;
      const T val = static_cast<T>(next_u64());
      if (op <= 2u || model.empty()) {
        ring.push_back(val);
        model.push_back(val);
      } else if (op <= 4u) {
        ring.push_front(val);
        model.push_front(val);
      } else if (op == 5u) {
        ring.pop_front();
        model.pop_front();
      } else if (op == 6u) {
        ring.pop_back();
        model.pop_back();
      } else if (op == 7u) {
        const size_t idx = static_cast<size_t>(next_u64() % (model.size() + 1u));
        ring.insert(idx, val);
        model.insert(model.begin() + static_cast<std::ptrdiff_t>(idx), val);
      } else if (op == 8u) {
        const size_t idx = static_cast<size_t>(next_u64() % model.size());
        ring.erase(idx);
        model.erase(model.begin() + static_cast<std::ptrdiff_t>(idx));
      } else {
        // Periodic reverse, self-append, copy/assign, and contiguous copy checks.
        if (step % 2 == 0) {
          ring.Reverse();
          std::reverse(model.begin(), model.end());
        } else if (model.size() < 64u) {
          ring.AppendFromRing(ring);
          const size_t old_n = model.size();
          for (size_t k = 0u; k < old_n; ++k) {
            model.push_back(model[k]);
          }
        }
      }

      ASSERT_EQ(ring.size(), model.size());
      if (!model.empty()) {
        ASSERT_EQ(ring.front(), model.front());
        ASSERT_EQ(ring.back(), model.back());
      }
      if (step % 50 == 0) {
        svpp::sim::PackedRingBuf<T> copy_constructed(ring);
        EXPECT_EQ(copy_constructed, ring);
        std::vector<T> flat(ring.size());
        ring.CopyToContiguous(flat.data(), flat.size());
        for (size_t i = 0u; i < model.size(); ++i) {
          ASSERT_EQ(ring[i], model[i]);
          ASSERT_EQ(flat[i], model[i]);
        }
      }
    }
    ring.Linearize();
    ASSERT_EQ(ring.size(), model.size());
    for (size_t i = 0u; i < model.size(); ++i) {
      ASSERT_EQ(ring[i], model[i]);
      ASSERT_EQ(ring.LinearData()[i], model[i]);
    }
  };

  stress_ring.template operator()<uint8_t>();
  stress_ring.template operator()<uint16_t>();
  stress_ring.template operator()<uint32_t>();
  stress_ring.template operator()<uint64_t>();

  // End-to-end SV wrapped queue checkpoint save and restore check.
  constexpr std::string_view kSv = R"sv(
    module top;
      int q[$];
      initial begin
        for (int i = 0; i < 20; ++i) q.push_back(i * 10);
        for (int i = 0; i < 12; ++i) void'(q.pop_front());
        for (int i = 0; i < 10; ++i) q.push_front(-i - 1);
        q.insert(5, 777);
        q.delete(2);
        #5;
        $display("WRAP sz=%0d head=%0d mid=%0d tail=%0d sum=%0d",
                 q.size(), q[0], q[4], q[q.size()-1], q.sum());
        $finish;
      end
    endmodule
  )sv";

  auto design = svpp::frontend::CompileString("ring_wrap_ckpt.sv", std::string(kSv));
  ASSERT_TRUE(design.has_value()) << design.error().Format();
  const std::filesystem::path ckpt_path =
      std::filesystem::temp_directory_path() / "svpp_packed_ring_wrap_ckpt.bin";
  std::error_code ec;
  std::filesystem::remove(ckpt_path, ec);

  {
    Kernel k1(*design);
    auto r1 = k1.RunUntil(2u);
    ASSERT_TRUE(r1.has_value()) << r1.error().Format();
    auto st = k1.SaveCheckpoint(ckpt_path);
    ASSERT_TRUE(st.has_value()) << st.error().Format();
  }

  Kernel k2(*design);
  auto load_st = k2.LoadCheckpoint(ckpt_path);
  std::filesystem::remove(ckpt_path, ec);
  ASSERT_TRUE(load_st.has_value()) << load_st.error().Format();
  auto r2 = k2.Run();
  ASSERT_TRUE(r2.has_value()) << r2.error().Format();

  Kernel k_ref(*design);
  auto r_ref = k_ref.Run();
  ASSERT_TRUE(r_ref.has_value()) << r_ref.error().Format();
  EXPECT_EQ(r2->stdout_text, r_ref->stdout_text);

  const auto* q2 = k2.Heap().GetQueue(ReadSignalHandle(k2, "q"));
  ASSERT_NE(q2, nullptr);
  EXPECT_TRUE(q2->IsPacked());
}

TEST(SvppPackedHvlTest, UnboxedCallersAndPackedReductionsParity) {
  constexpr std::string_view kSv = R"sv(
    module top;
      byte b_da[];
      byte b_empty[];
      shortint s_q[$];
      int i_da[];
      bit [7:0] u8_q[$];
      bit [15:0] u16_da[];
      bit [63:0] u64_q[$];
      bit [7:0] u8_empty[$];
      byte fixed_arr[4];

      function automatic int sum_da_arg(byte a[]);
        return int'(a.sum());
      endfunction

      function automatic int sum_q_arg(byte q[$]);
        return int'(q.sum());
      endfunction

      task automatic bump_out(inout byte x, output int y);
        x = x + 8'd5;
        y = 32'd999;
      endtask

      initial begin
        byte b_min[$], b_max[$], b_emin[$];
        shortint s_min[$], s_max[$];
        bit [7:0] u8_min[$], u8_max[$];
        bit [63:0] u64_min[$], u64_max[$];
        byte pop_f, pop_b;
        int m_da, m_q;

        // Signed byte dynarray with wrap-around overflow in sum/product.
        b_da = '{8'sd100, 8'sd50, -8'sd10, 8'sd3};
        b_min = b_da.min();
        b_max = b_da.max();
        b_emin = b_empty.min();

        // Signed shortint queue (force ring wrap-around before reducing).
        s_q = '{16'sd10, -16'sd200, 16'sd300, -16'sd5};
        void'(s_q.pop_front());
        s_q.push_front(-16'sd1000);
        s_q.push_back(16'sd500);
        s_min = s_q.min();
        s_max = s_q.max();

        // Unsigned 8-bit queue, 16-bit dynarray, 64-bit queue.
        u8_q = '{8'hF0, 8'h3C, 8'hFF, 8'h01};
        u8_min = u8_q.min();
        u8_max = u8_q.max();

        u16_da = '{16'h00FF, 16'h0F0F, 16'hF0F0};
        u64_q = '{64'hFFFF_FFFF_FFFF_FFFE, 64'h0000_0000_0000_0005, 64'h8000_0000_0000_0000};
        u64_min = u64_q.min();
        u64_max = u64_q.max();

        // Fixed array marshaling into packed dynarray & queue formals.
        fixed_arr[0] = 10;
        fixed_arr[1] = 20;
        fixed_arr[2] = -5;
        fixed_arr[3] = 7;
        m_da = sum_da_arg(fixed_arr);
        m_q = sum_q_arg(fixed_arr);

        // Captured output/inout on packed dynarray & queue elements.
        i_da = new[2];
        i_da[0] = 11;
        bump_out(b_da[3], i_da[1]);

        // Unboxed queue pop_front() / pop_back().
        pop_f = u8_q.pop_front();
        pop_b = u8_q.pop_back();

        $display("B sum=%0d prod=%0d and=%02h or=%02h xor=%02h min=%0d max=%0d",
                 b_da.sum(), b_da.product(), b_da.and(), b_da.or(), b_da.xor(),
                 b_min[0], b_max[0]);
        $display("EMPTY sum=%0d prod=%0d and=%0d or=%0d xor=%0d minsz=%0d qsum=%0d",
                 b_empty.sum(), b_empty.product(), b_empty.and(), b_empty.or(), b_empty.xor(),
                 b_emin.size(), u8_empty.sum());
        $display("SQ sum=%0d min=%0d max=%0d", s_q.sum(), s_min[0], s_max[0]);
        $display("U8 sum=%0d and=%02h or=%02h xor=%02h min=%02h max=%02h pop=%02h,%02h",
                 u8_q.sum(), u8_q.and(), u8_q.or(), u8_q.xor(),
                 u8_min[0], u8_max[0], pop_f, pop_b);
        $display("U16 and=%04h or=%04h xor=%04h", u16_da.and(), u16_da.or(), u16_da.xor());
        $display("U64 min=%016h max=%016h", u64_min[0], u64_max[0]);
        $display("MARSHAL da=%0d q=%0d OUT b3=%0d i1=%0d", m_da, m_q, b_da[3], i_da[1]);
        $finish;
      end
    endmodule
  )sv";

  auto design = svpp::frontend::CompileString("packed_reductions_parity.sv", std::string(kSv));
  ASSERT_TRUE(design.has_value()) << design.error().Format();
  Kernel kernel(*design);
  auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().Format();

  // Compute expected values directly in C++ for exact bit-width parity:
  // b_da after bump_out: {100, 50, -10, 8}
  //   sum = int8_t(100 + 50 - 10 + 8) = int8_t(148) = -108
  //   prod = int8_t(100 * 50 * -10 * 8) = int8_t(-400000) = int8_t(0x80) = -128
  //   and = 0x64 & 0x32 & 0xF6 & 0x08 = 0x00
  //   or  = 0x64 | 0x32 | 0xF6 | 0x08 = 0xFE
  //   xor = 0x64 ^ 0x32 ^ 0xF6 ^ 0x08 = 0xA8
  //   b_min/b_max were taken before bump_out ({100, 50, -10, 3}): min=-10, max=100
  // s_q: {-1000, -200, 300, -5, 500} -> sum=-405, min=-1000, max=500
  // u8_q before pop: {0xF0, 0x3C, 0xFF, 0x01} -> min=01, max=ff, pop_f=f0, pop_b=01
  // u8_q after pop: {0x3C, 0xFF} -> sum=uint8_t(0x3C+0xFF)=0x3B=59, and=3c, or=ff, xor=c3
  // u16_da: {0x00FF, 0x0F0F, 0xF0F0} -> and=0000, or=ffff, xor=ff00
  // u64_q: min=5, max=fffffffffffffffe
  EXPECT_EQ(res->stdout_text,
            "B sum=-108 prod=-128 and=00 or=fe xor=a8 min=-10 max=100\n"
            "EMPTY sum=0 prod=0 and=0 or=0 xor=0 minsz=0 qsum=0\n"
            "SQ sum=-405 min=-1000 max=500\n"
            "U8 sum=59 and=3c or=ff xor=c3 min=01 max=ff pop=f0,01\n"
            "U16 and=0000 or=ffff xor=ff00\n"
            "U64 min=0000000000000005 max=fffffffffffffffe\n"
            "MARSHAL da=32 q=32 OUT b3=8 i1=999\n");

  const HvlHeap& heap = kernel.Heap();
  for (std::string_view name : {"b_da", "i_da", "u16_da"}) {
    const auto* da = heap.GetDynArray(ReadSignalHandle(kernel, name));
    ASSERT_NE(da, nullptr) << name;
    EXPECT_TRUE(da->IsPacked()) << name;
  }
  for (std::string_view name : {"s_q", "u8_q", "u64_q"}) {
    const auto* q = heap.GetQueue(ReadSignalHandle(kernel, name));
    ASSERT_NE(q, nullptr) << name;
    EXPECT_TRUE(q->IsPacked()) << name;
  }
}

TEST(SvppPackedHvlTest, LazyQueueFourStateArrayAndRuntimeClassReceiver) {
  constexpr std::string_view kSv = R"sv(
    class Holder;
      logic [7:0] q4[$];
      bit [7:0] q2[$];
    endclass

    module top;
      logic [7:0] larr[4][$];
      bit [7:0] barr[4][$];
      Holder h;

      function automatic Holder get_holder();
        return h;
      endfunction

      initial begin
        larr[0].push_back(8'bxxxx_1010);
        larr[0].push_back(8'bzzzz_0101);
        barr[0].push_back(8'h5A);
        h = new();
        get_holder().q4.push_back(8'b10xx_zz01);
        get_holder().q2.push_back(8'hAB);
        $display("LARR=%b,%b BARR=%02h Q4=%b Q2=%02h",
                 larr[0][0], larr[0][1], barr[0][0], h.q4[0], h.q2[0]);
        $finish;
      end
    endmodule
  )sv";

  auto design = svpp::frontend::CompileString("lazy_4s_arr_recv.sv", std::string(kSv));
  ASSERT_TRUE(design.has_value()) << design.error().Format();
  Kernel kernel(*design);
  auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text, "LARR=xxxx1010,zzzz0101 BARR=5a Q4=10xxzz01 Q2=ab\n");

  const HvlHeap& heap = kernel.Heap();
  const auto* barr_outer = heap.GetDynArray(ReadSignalHandle(kernel, "barr"));
  ASSERT_NE(barr_outer, nullptr);
  const auto* barr0_q = heap.GetQueue(barr_outer->Get(0).AsHandle());
  ASSERT_NE(barr0_q, nullptr);
  EXPECT_TRUE(barr0_q->IsPacked());

  const auto* larr_outer = heap.GetDynArray(ReadSignalHandle(kernel, "larr"));
  ASSERT_NE(larr_outer, nullptr);
  const auto* larr0_q = heap.GetQueue(larr_outer->Get(0).AsHandle());
  ASSERT_NE(larr0_q, nullptr);
  EXPECT_FALSE(larr0_q->IsPacked());

  const auto* h_obj = heap.GetObject(sv::ObjectId(ReadSignalHandle(kernel, "h")));
  ASSERT_NE(h_obj, nullptr);
  ASSERT_GE(h_obj->fields.size(), 2u);
  const auto* q4 = heap.GetQueue(h_obj->fields[0].AsHandle());
  const auto* q2 = heap.GetQueue(h_obj->fields[1].AsHandle());
  ASSERT_NE(q4, nullptr);
  ASSERT_NE(q2, nullptr);
  EXPECT_FALSE(q4->IsPacked());
  EXPECT_TRUE(q2->IsPacked());
}

TEST(SvppPackedHvlTest, MixedFourStateStructQueueSubfieldWritePreservesUnknowns) {
  constexpr std::string_view kSv = R"sv(
    module top;
      typedef struct packed {
        logic [3:0] a;
        bit [3:0] b;
      } mixed_s;

      struct {
        mixed_s q[$];
      } w;

      struct {
        bit [7:0] q[$];
      } p;

      logic [3:0] a_before;
      initial begin
        w.q[0].b = 4'h5;
        a_before = w.q[0].a;
        w.q[0].a = 4'b10xx;
        p.q[0][3:0] = 4'hA;
        $display("BEFORE=%b AFTER=%b,%h P=%02h", a_before, w.q[0].a, w.q[0].b, p.q[0]);
        $finish;
      end
    endmodule
  )sv";

  auto design = svpp::frontend::CompileString("mixed_struct_q_subfield.sv", std::string(kSv));
  ASSERT_TRUE(design.has_value()) << design.error().Format();
  Kernel kernel(*design);
  auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text, "BEFORE=xxxx AFTER=10xx,5 P=0a\n");

  const HvlHeap& heap = kernel.Heap();
  const auto* w_q = heap.GetQueue(ReadSignalHandle(kernel, "w"));
  const auto* p_q = heap.GetQueue(ReadSignalHandle(kernel, "p"));
  ASSERT_NE(w_q, nullptr);
  ASSERT_NE(p_q, nullptr);
  EXPECT_FALSE(w_q->IsPacked());
  EXPECT_TRUE(p_q->IsPacked());
}

TEST(SvppPackedHvlTest, WideFixedArrayMarshalHeapByteAccountingZeroDrift) {
  constexpr std::string_view kSv = R"sv(
    module top;
      logic [127:0] wide_arr[4];

      function automatic logic [127:0] read_q(logic [127:0] q[$]);
        logic [127:0] out_v;
        out_v = q[1];
        q.delete();
        return out_v;
      endfunction

      function automatic logic [127:0] read_da(logic [127:0] da[]);
        logic [127:0] out_v;
        out_v = da[2];
        da.delete();
        return out_v;
      endfunction

      initial begin
        wide_arr[0] = 128'h1111_2222_3333_4444_5555_6666_7777_8888;
        wide_arr[1] = {64'hDEAD_BEEF_CAFE_BABE, 64'hxxxx_1234_zzzz_5678};
        wide_arr[2] = {64'hzzzz_AAAA_xxxx_BBBB, 64'h0123_4567_89AB_CDEF};
        wide_arr[3] = 128'hFFFF_EEEE_DDDD_CCCC_BBBB_AAAA_9999_8888;
        $display("Q=%h DA=%h", read_q(wide_arr), read_da(wide_arr));
        $finish;
      end
    endmodule
  )sv";

  auto design = svpp::frontend::CompileString("wide_fixed_marshal.sv", std::string(kSv));
  ASSERT_TRUE(design.has_value()) << design.error().Format();
  Kernel kernel(*design);
  auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text,
            "Q=deadbeefcafebabexxxx1234zzzz5678 DA=zzzzaaaaxxxxbbbb0123456789abcdef\n");

  (void)kernel.CollectGarbage();
  EXPECT_EQ(kernel.Heap().EstimatedBytes(), 0u);
}

TEST(SvppPackedHvlTest, NewDynArrayCopyPreservesTargetWidthSignednessAndState) {
  constexpr std::string_view kSv = R"sv(
    module top;
      logic [7:0] lsrc[];
      bit [7:0] mat[][];
      byte bsrc[];
      int idst[];
      int i0_before;

      initial begin
        lsrc = '{8'h12, 8'b1010_xxxx};
        mat = new[1];
        mat[0] = new[4](lsrc);

        bsrc = '{-8'sd5, 8'sd10};
        idst = new[4](bsrc);
        i0_before = idst[0];
        idst[0] = 300;

        $display("MAT=%02h,%02h,%02h,%02h IDST=%0d->%0d,%0d,%0d,%0d",
                 mat[0][0], mat[0][1], mat[0][2], mat[0][3],
                 i0_before, idst[0], idst[1], idst[2], idst[3]);
        $finish;
      end
    endmodule
  )sv";

  auto design = svpp::frontend::CompileString("new_copy_target_meta.sv", std::string(kSv));
  ASSERT_TRUE(design.has_value()) << design.error().Format();
  Kernel kernel(*design);
  auto res = kernel.Run();
  ASSERT_TRUE(res.has_value()) << res.error().Format();
  EXPECT_EQ(res->stdout_text, "MAT=12,a0,00,00 IDST=-5->300,10,0,0\n");

  const HvlHeap& heap = kernel.Heap();
  const auto* mat_da = heap.GetDynArray(ReadSignalHandle(kernel, "mat"));
  ASSERT_NE(mat_da, nullptr);
  const auto* row0 = heap.GetDynArray(mat_da->Get(0).AsHandle());
  ASSERT_NE(row0, nullptr);
  EXPECT_TRUE(row0->IsPacked());
  EXPECT_EQ(row0->elem_width, 8u);
  EXPECT_FALSE(row0->elem_four_state);

  const auto* idst_da = heap.GetDynArray(ReadSignalHandle(kernel, "idst"));
  ASSERT_NE(idst_da, nullptr);
  EXPECT_TRUE(idst_da->IsPacked());
  EXPECT_EQ(idst_da->elem_width, 32u);
  EXPECT_TRUE(idst_da->elem_signed);
  EXPECT_FALSE(idst_da->elem_four_state);
}

}  // namespace
