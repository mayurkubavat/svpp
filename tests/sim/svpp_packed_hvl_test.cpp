/// @file svpp_packed_hvl_test.cpp
/// @brief Unit, end-to-end SV, and memory/throughput benchmark tests for
///        packed 2-state `DynArraySlot` and `QueueSlot` storage (1/2/4/8 bytes
///        per element instead of boxed `HvlValue`).

#include <fmt/format.h>
#include <gtest/gtest.h>

#include <chrono>
#include <cstdint>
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

}  // namespace
