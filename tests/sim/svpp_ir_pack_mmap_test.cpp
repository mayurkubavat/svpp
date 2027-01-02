// =============================================================================
// svpp_ir_pack_mmap_test.cpp — Zero-Copy mmap FlatBuffers SoA IR Pack Suite
// =============================================================================

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

#include "svpp/base/error.hpp"
#include "svpp/base/logic4.hpp"
#include "svpp/cache/cas_store.hpp"
#include "svpp/frontend/lower.hpp"
#include "svpp/ir/codec.hpp"
#include "svpp/ir/design.hpp"
#include "svpp/ir/ir_pack_generated.h"
#include "svpp/ir/mapped_view.hpp"
#include "svpp/sim/ir_cache_codegen.hpp"
#include "svpp/sim/kernel.hpp"

namespace {

using svpp::ArrayId;
using svpp::ErrorCode;
using svpp::Logic4;
using svpp::ProcessId;
using svpp::ScopeId;
using svpp::SignalId;
using svpp::ir::DeserializeSimDesignFromBuffer;
using svpp::ir::kIrCacheLayoutFingerprint;
using svpp::ir::kIrCacheSchemaVersion;
using svpp::ir::kIrPackContainerVersion;
using svpp::ir::kIrPackEnvelopeBytes;
using svpp::ir::kIrPackEnvelopeMagic;
using svpp::ir::MappedSimDesignView;
using svpp::ir::SaveSimDesignPack;
using svpp::ir::SerializeSimDesignToBuffer;
using svpp::sim::LoadSimDesignCache;
using svpp::sim::SaveSimDesignCache;

struct ScopedTempDir {
  std::filesystem::path dir;
  explicit ScopedTempDir(std::string_view tag) {
    static std::atomic<uint64_t> seq{0u};
    const auto stamp =
        static_cast<uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count());
    dir = std::filesystem::temp_directory_path() /
          ("svpp_ir_pack_mmap_" + std::string(tag) + "_" + std::to_string(stamp) + "_" +
           std::to_string(seq.fetch_add(1u, std::memory_order_relaxed)));
    std::filesystem::create_directories(dir);
  }
  ~ScopedTempDir() {
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
  }
};

std::vector<uint8_t> ReadAllBytes(const std::filesystem::path& path) {
  std::ifstream ifs(path, std::ios::binary);
  EXPECT_TRUE(ifs.is_open()) << path.string();
  return std::vector<uint8_t>((std::istreambuf_iterator<char>(ifs)),
                              std::istreambuf_iterator<char>());
}

std::vector<uint8_t> WrapEnvelope(std::span<const uint8_t> payload) {
  std::vector<uint8_t> out;
  out.reserve(kIrPackEnvelopeBytes + payload.size());
  out.insert(out.end(), kIrPackEnvelopeMagic.begin(), kIrPackEnvelopeMagic.end());
  for (uint32_t i = 0; i < 8u; ++i) {
    out.push_back(
        static_cast<uint8_t>((static_cast<uint64_t>(payload.size()) >> (i * 8u)) & 0xFFu));
  }
  const auto digest = svpp::cache::Blake3Stream::HashBytes(payload);
  out.insert(out.end(), digest.bytes.begin(), digest.bytes.end());
  out.insert(out.end(), payload.begin(), payload.end());
  return out;
}

void WriteBytes(const std::filesystem::path& path, std::span<const uint8_t> bytes) {
  std::ofstream ofs(path, std::ios::binary | std::ios::trunc);
  ASSERT_TRUE(ofs.is_open()) << path.string();
  ofs.write(reinterpret_cast<const char*>(bytes.data()),
            static_cast<std::streamsize>(bytes.size()));
  ASSERT_TRUE(ofs.good());
}

std::string CompileAndRunOutput(const svpp::ir::SimDesign& design) {
  svpp::sim::Kernel kernel(design);
  auto res = kernel.Run();
  EXPECT_TRUE(res.has_value()) << (res.has_value() ? "" : res.error().Format());
  return res.has_value() ? res->stdout_text : std::string{};
}

constexpr std::string_view kSampleHierarchySv = R"sv(
`timescale 1ns/1ps
module leaf(input logic [7:0] din, output logic [7:0] dout);
  logic [7:0] mem [0:3];
  assign dout = din + 8'd1;
  initial begin
    mem[0] = 8'hAA;
    mem[1] = 8'h55;
  end
endmodule

module top;
  logic [7:0] bus_a = 8'h10;
  logic [7:0] bus_b;
  leaf u_leaf(.din(bus_a), .dout(bus_b));
  initial begin
    #1;
    $display("TOP=%02x,%02x", bus_a, bus_b);
    $finish;
  end
endmodule
)sv";

// =============================================================================
// 1. 16-Byte mmap Alignment & Unaligned Subspan Fallback
// =============================================================================

TEST(SvppIrPackMmapTest, MmapAlignmentAndUnalignedSubspanFallback) {
  static_assert(kIrPackEnvelopeBytes == 48u);
  static_assert(kIrPackEnvelopeBytes % 16u == 0u);

  auto compiled = svpp::frontend::CompileString("align.sv", std::string(kSampleHierarchySv));
  ASSERT_TRUE(compiled.has_value()) << compiled.error().Format();

  ScopedTempDir tmp("align");
  const auto pack_path = tmp.dir / "align.svpack";
  std::string blake3_hex;
  uint64_t payload_bytes = 0u;
  auto save_st = SaveSimDesignPack(*compiled, pack_path, "align_fp", &blake3_hex, &payload_bytes);
  ASSERT_TRUE(save_st.has_value()) << save_st.error().Format();
  EXPECT_EQ(blake3_hex.size(), 64u);
  EXPECT_GT(payload_bytes, 0u);

  // Mapped file payload pointer must be 16-byte aligned directly inside the mmap region.
  {
    auto view = MappedSimDesignView::Open(pack_path, "align_fp");
    ASSERT_TRUE(view.has_value()) << view.error().Format();
    ASSERT_TRUE(view->IsOpen());
    EXPECT_EQ(reinterpret_cast<uintptr_t>(view->PayloadData()) % 16u, 0u);
    EXPECT_EQ(view->PayloadSpan().size(), payload_bytes);
    const auto meta = view->Metadata();
    EXPECT_EQ(meta.content_blake3, blake3_hex);
    EXPECT_EQ(meta.source_fingerprint, "align_fp");
    EXPECT_EQ(meta.payload_bytes, payload_bytes);
  }

  // Unaligned in-memory subspan offsets (+1 and +3) must fall back to an aligned copy cleanly.
  auto raw_buf = SerializeSimDesignToBuffer(*compiled);
  ASSERT_TRUE(raw_buf.has_value()) << raw_buf.error().Format();
  const std::string expected_out = CompileAndRunOutput(*compiled);

  for (size_t pad : {size_t{1u}, size_t{3u}}) {
    std::vector<uint8_t> shifted(pad + raw_buf->size(), 0xCCu);
    std::copy(raw_buf->begin(), raw_buf->end(), shifted.begin() + static_cast<std::ptrdiff_t>(pad));
    const std::span<const uint8_t> unaligned_view(shifted.data() + pad, raw_buf->size());
    ASSERT_NE(reinterpret_cast<uintptr_t>(unaligned_view.data()) % 16u, 0u);

    auto view = MappedSimDesignView::FromBuffer(unaligned_view);
    ASSERT_TRUE(view.has_value()) << view.error().Format();
    EXPECT_EQ(reinterpret_cast<uintptr_t>(view->PayloadData()) % 16u, 0u);

    auto hydrated = view->Hydrate();
    ASSERT_TRUE(hydrated.has_value()) << hydrated.error().Format();
    EXPECT_EQ(CompileAndRunOutput(*hydrated), expected_out);
  }
}

// =============================================================================
// 2. Zero-Copy O(1) Lookups & Metadata Views
// =============================================================================

TEST(SvppIrPackMmapTest, ZeroCopyQueriesAndMetadataViews) {
  auto compiled = svpp::frontend::CompileString("queries.sv", std::string(kSampleHierarchySv));
  ASSERT_TRUE(compiled.has_value()) << compiled.error().Format();

  ScopedTempDir tmp("queries");
  const auto pack_path = tmp.dir / "queries.svpack";
  ASSERT_TRUE(SaveSimDesignPack(*compiled, pack_path, "queries_fp").has_value());

  auto view = MappedSimDesignView::Open(pack_path, "queries_fp");
  ASSERT_TRUE(view.has_value()) << view.error().Format();

  const auto meta = view->Metadata();
  EXPECT_EQ(meta.container_version, kIrPackContainerVersion);
  EXPECT_EQ(meta.schema_version, kIrCacheSchemaVersion);
  EXPECT_EQ(meta.layout_fingerprint, kIrCacheLayoutFingerprint);
  EXPECT_EQ(meta.source_fingerprint, "queries_fp");
  EXPECT_EQ(meta.content_blake3.size(), 64u);
  EXPECT_EQ(meta.scope_count, compiled->scopes.size());
  EXPECT_EQ(meta.signal_count, compiled->signals.size());
  EXPECT_EQ(meta.signal_alias_count, compiled->signal_aliases.size());
  EXPECT_EQ(meta.array_count, compiled->arrays.size());
  EXPECT_EQ(meta.process_count, compiled->processes.size());

  // Scope lookup + ScopeInfo.
  const auto top_sc = view->FindScope("top");
  ASSERT_TRUE(top_sc.has_value());
  EXPECT_EQ(*top_sc, compiled->FindScope("top"));
  const auto top_info = view->ScopeInfo(*top_sc);
  ASSERT_TRUE(top_info.has_value());
  EXPECT_EQ(top_info->full_path, "top");
  EXPECT_EQ(top_info->module_name, "top");
  EXPECT_GE(top_info->child_count, 1u);

  const auto leaf_sc = view->FindScope("top.u_leaf");
  ASSERT_TRUE(leaf_sc.has_value());
  const auto leaf_info = view->ScopeInfo(*leaf_sc);
  ASSERT_TRUE(leaf_info.has_value());
  EXPECT_EQ(leaf_info->name, "u_leaf");
  EXPECT_EQ(leaf_info->module_name, "leaf");
  EXPECT_EQ(leaf_info->parent, *top_sc);

  // Signal lookup + SignalInfo.
  const auto bus_a = view->FindSignal("top.bus_a");
  ASSERT_TRUE(bus_a.has_value());
  EXPECT_EQ(*bus_a, compiled->FindSignal("top.bus_a"));
  const auto bus_a_info = view->SignalInfo(*bus_a);
  ASSERT_TRUE(bus_a_info.has_value());
  EXPECT_EQ(bus_a_info->name, "bus_a");
  EXPECT_EQ(bus_a_info->full_path, "top.bus_a");
  EXPECT_EQ(bus_a_info->width, 8u);
  EXPECT_EQ(bus_a_info->msb, 7);
  EXPECT_EQ(bus_a_info->lsb, 0);
  EXPECT_TRUE(bus_a_info->four_state);

  // Collapsed port alias lookup (when present) and alias resolution through FindSignal.
  for (size_t i = 0; i < compiled->signal_aliases.size(); ++i) {
    const auto& al = compiled->signal_aliases[i];
    const auto found_alias = view->FindSignalAlias(al.full_path);
    ASSERT_TRUE(found_alias.has_value()) << al.full_path;
    EXPECT_EQ(*found_alias, static_cast<uint32_t>(i));
    const auto resolved_sig = view->FindSignal(al.full_path);
    ASSERT_TRUE(resolved_sig.has_value()) << al.full_path;
    EXPECT_EQ(*resolved_sig, al.target);
  }

  // Unpacked array lookup.
  const auto mem_arr = view->FindArray("top.u_leaf.mem");
  ASSERT_TRUE(mem_arr.has_value());
  EXPECT_EQ(*mem_arr, compiled->FindArray("top.u_leaf.mem"));

  // Missing paths & out-of-bounds IDs return std::nullopt.
  EXPECT_FALSE(view->FindSignal("top.does_not_exist").has_value());
  EXPECT_FALSE(view->FindSignalAlias("top.does_not_exist").has_value());
  EXPECT_FALSE(view->FindScope("top.no_such_scope").has_value());
  EXPECT_FALSE(view->FindArray("top.no_such_array").has_value());
  EXPECT_FALSE(view->SignalInfo(SignalId(999'999u)).has_value());
  EXPECT_FALSE(view->SignalInfo(SignalId::Invalid()).has_value());
  EXPECT_FALSE(view->ScopeInfo(ScopeId(999'999u)).has_value());
  EXPECT_FALSE(view->ScopeInfo(ScopeId::Invalid()).has_value());
}

// =============================================================================
// 3. Concurrent Multi-Thread Reads on Shared & Independent mmap Views
// =============================================================================

TEST(SvppIrPackMmapTest, ConcurrentMultiThreadReadsAndHandles) {
  auto compiled = svpp::frontend::CompileString("mt.sv", std::string(kSampleHierarchySv));
  ASSERT_TRUE(compiled.has_value()) << compiled.error().Format();

  ScopedTempDir tmp("mt");
  const auto pack_path = tmp.dir / "mt.svpack";
  ASSERT_TRUE(SaveSimDesignPack(*compiled, pack_path, "mt_fp").has_value());

  auto shared_view = MappedSimDesignView::Open(pack_path, "mt_fp");
  ASSERT_TRUE(shared_view.has_value()) << shared_view.error().Format();
  const auto expected_sig = compiled->FindSignal("top.bus_a");
  const auto expected_sc = compiled->FindScope("top.u_leaf");
  const auto expected_arr = compiled->FindArray("top.u_leaf.mem");
  ASSERT_TRUE(expected_sig.has_value());
  ASSERT_TRUE(expected_sc.has_value());
  ASSERT_TRUE(expected_arr.has_value());

  constexpr int kThreads = 8;
  std::atomic<int> failures{0};

  // (a) Concurrent reads on a single shared MappedSimDesignView instance.
  {
    std::vector<std::thread> workers;
    workers.reserve(kThreads);
    for (int t = 0; t < kThreads; ++t) {
      workers.emplace_back([&]() {
        for (int iter = 0; iter < 200; ++iter) {
          if (shared_view->FindSignal("top.bus_a") != expected_sig ||
              shared_view->FindScope("top.u_leaf") != expected_sc ||
              shared_view->FindArray("top.u_leaf.mem") != expected_arr ||
              shared_view->FindSignal("top.missing").has_value()) {
            failures.fetch_add(1, std::memory_order_relaxed);
            return;
          }
          const auto si = shared_view->SignalInfo(*expected_sig);
          const auto sci = shared_view->ScopeInfo(*expected_sc);
          if (!si.has_value() || si->width != 8u || !sci.has_value() || sci->name != "u_leaf") {
            failures.fetch_add(1, std::memory_order_relaxed);
            return;
          }
        }
        auto hyd = shared_view->Hydrate();
        if (!hyd.has_value() || hyd->FindSignal("top.bus_a") != expected_sig) {
          failures.fetch_add(1, std::memory_order_relaxed);
        }
      });
    }
    for (auto& w : workers) {
      w.join();
    }
  }
  EXPECT_EQ(failures.load(), 0);

  // (b) Multiple concurrent MappedSimDesignView::Open handles on the same file.
  {
    std::vector<std::thread> workers;
    workers.reserve(kThreads);
    for (int t = 0; t < kThreads; ++t) {
      workers.emplace_back([&]() {
        for (int iter = 0; iter < 16; ++iter) {
          auto local_view = MappedSimDesignView::Open(pack_path, "mt_fp");
          if (!local_view.has_value() ||
              reinterpret_cast<uintptr_t>(local_view->PayloadData()) % 16u != 0u ||
              local_view->FindSignal("top.bus_a") != expected_sig ||
              local_view->Metadata().signal_count != compiled->signals.size()) {
            failures.fetch_add(1, std::memory_order_relaxed);
            return;
          }
        }
      });
    }
    for (auto& w : workers) {
      w.join();
    }
  }
  EXPECT_EQ(failures.load(), 0);
}

// =============================================================================
// 4. Independent Section Version Evolution (Forward-Compatible vs Incompatible)
// =============================================================================

TEST(SvppIrPackMmapTest, SectionVersionEvolutionForwardCompatAndIncompatibleReject) {
  auto build_with_section_version = [](uint16_t section_id, uint16_t writer_ver,
                                       uint16_t min_reader_ver) {
    flatbuffers::FlatBufferBuilder fbb(256);
    const std::vector<svpp::ir_pack::SectionVersionFb> secs = {
        svpp::ir_pack::SectionVersionFb(section_id, writer_ver, min_reader_ver, 0u),
    };
    const auto hdr = svpp::ir_pack::CreateIrPackHeader(
        fbb, kIrPackContainerVersion, kIrCacheSchemaVersion, kIrCacheLayoutFingerprint,
        fbb.CreateString("sec_fp"), -9, -9, fbb.CreateVectorOfStructs(secs));
    const std::vector<uint8_t> sp_blob = {'t'};
    const std::vector<uint32_t> sp_offs = {0u, 0u, 1u};
    const auto sp = svpp::ir_pack::CreateStringPoolSection(fbb, fbb.CreateVector(sp_blob),
                                                           fbb.CreateVector(sp_offs));
    svpp::ir_pack::FinishIrPackBuffer(fbb, svpp::ir_pack::CreateIrPack(fbb, hdr, sp));
    return WrapEnvelope(std::span<const uint8_t>(fbb.GetBufferPointer(), fbb.GetSize()));
  };

  ScopedTempDir tmp("secver");

  // Higher additive writer_version (5) with min_reader_version (1) <= supported loads cleanly.
  {
    const auto p = tmp.dir / "additive.svpack";
    WriteBytes(p, build_with_section_version(7u, 5u, 1u));
    auto view = MappedSimDesignView::Open(p, "sec_fp");
    ASSERT_TRUE(view.has_value()) << view.error().Format();
    auto hyd = view->Hydrate();
    ASSERT_TRUE(hyd.has_value()) << hyd.error().Format();
  }

  // min_reader_version (2) > supported (1), re-signed with valid BLAKE3, fails closed with kIo.
  {
    const auto p = tmp.dir / "incompatible.svpack";
    WriteBytes(p, build_with_section_version(7u, 2u, 2u));
    auto view = MappedSimDesignView::Open(p, "sec_fp");
    ASSERT_FALSE(view.has_value());
    EXPECT_EQ(view.error().code, ErrorCode::kIo);
  }

  // Unknown future section_id (99) with min_reader_version == 0 is ignorable, while
  // min_reader_version == 1 fails closed.
  {
    const auto p_ok = tmp.dir / "future_opt.svpack";
    WriteBytes(p_ok, build_with_section_version(99u, 1u, 0u));
    EXPECT_TRUE(MappedSimDesignView::Open(p_ok, "sec_fp").has_value());

    const auto p_req = tmp.dir / "future_req.svpack";
    WriteBytes(p_req, build_with_section_version(99u, 1u, 1u));
    auto res = MappedSimDesignView::Open(p_req, "sec_fp");
    ASSERT_FALSE(res.has_value());
    EXPECT_EQ(res.error().code, ErrorCode::kIo);
  }
}

// =============================================================================
// 5. Crafted Cyclic Arena Graphs Fail Closed Without Stack Overflow
// =============================================================================

TEST(SvppIrPackMmapTest, RejectsCyclicExprAndStmtArenasWithoutStackOverflow) {
  auto make_base_sections = [](flatbuffers::FlatBufferBuilder& fbb) {
    const auto hdr = svpp::ir_pack::CreateIrPackHeader(
        fbb, kIrPackContainerVersion, kIrCacheSchemaVersion, kIrCacheLayoutFingerprint,
        fbb.CreateString("cyc_fp"), -9, -9);
    const std::vector<uint8_t> sp_blob = {'t'};
    const std::vector<uint32_t> sp_offs = {0u, 0u, 1u};
    const auto sp = svpp::ir_pack::CreateStringPoolSection(fbb, fbb.CreateVector(sp_blob),
                                                           fbb.CreateVector(sp_offs));
    const std::vector<svpp::ir_pack::ScopeRowFb> sc_rows = {
        svpp::ir_pack::ScopeRowFb(0u, 0xFFFF'FFFFu, 1u, 1u, 1u, -9, -9, 0u, 0u, 0u, 0u, 0u, 0u, 0u,
                                  0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u),
    };
    const auto scopes = svpp::ir_pack::CreateScopesSection(fbb, fbb.CreateVectorOfStructs(sc_rows));
    return std::make_tuple(hdr, sp, scopes);
  };

  // (a) ExprArena self-cycle: expr[0] = Unary(operand = 0).
  {
    flatbuffers::FlatBufferBuilder fbb(512);
    auto [hdr, sp, scopes] = make_base_sections(fbb);
    const std::vector<svpp::ir_pack::ExprHeaderFb> exprs = {
        svpp::ir_pack::ExprHeaderFb(6u, 0u, 0u, 0u, 32u, 0xFFFF'FFFFu,
                                    svpp::ir_pack::SourceLocFb(0u, 0u, 0u)),
    };
    const std::vector<svpp::ir_pack::ExprUnaryFb> unaries = {
        svpp::ir_pack::ExprUnaryFb(0u, 0u, 0u, 0u, 0xFFFF'FFFFu),
    };
    const auto expr_arena = svpp::ir_pack::CreateExprArenaSection(
        fbb, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, fbb.CreateVectorOfStructs(exprs), 0, 0, 0, 0,
        0, fbb.CreateVectorOfStructs(unaries));
    const auto proc = svpp::ir_pack::CreateSimProcessFb(
        fbb, 0u, 0u, 0xFFFF'FFFFu,
        static_cast<uint8_t>(svpp::ir::SimProcessKind::kContinuousAssign), 0u, 0, 0, 0xFFFF'FFFFu,
        0u);
    const auto procs = svpp::ir_pack::CreateProcessesSection(
        fbb, fbb.CreateVector(std::vector<flatbuffers::Offset<svpp::ir_pack::SimProcessFb>>{proc}));
    svpp::ir_pack::FinishIrPackBuffer(
        fbb, svpp::ir_pack::CreateIrPack(fbb, hdr, sp, 0, 0, 0, scopes, 0, 0, 0, 0, 0, expr_arena,
                                         0, 0, procs));
    const auto raw = WrapEnvelope(std::span<const uint8_t>(fbb.GetBufferPointer(), fbb.GetSize()));
    auto res = DeserializeSimDesignFromBuffer(raw);
    ASSERT_FALSE(res.has_value());
    EXPECT_EQ(res.error().code, ErrorCode::kIo);
  }

  // (b) ExprArena 2-node cycle: expr[0] -> expr[1] -> expr[0].
  {
    flatbuffers::FlatBufferBuilder fbb(512);
    auto [hdr, sp, scopes] = make_base_sections(fbb);
    const std::vector<svpp::ir_pack::ExprHeaderFb> exprs = {
        svpp::ir_pack::ExprHeaderFb(6u, 0u, 0u, 0u, 32u, 0xFFFF'FFFFu,
                                    svpp::ir_pack::SourceLocFb(0u, 0u, 0u)),
        svpp::ir_pack::ExprHeaderFb(6u, 0u, 0u, 1u, 32u, 0xFFFF'FFFFu,
                                    svpp::ir_pack::SourceLocFb(0u, 0u, 0u)),
    };
    const std::vector<svpp::ir_pack::ExprUnaryFb> unaries = {
        svpp::ir_pack::ExprUnaryFb(0u, 0u, 0u, 1u, 0xFFFF'FFFFu),
        svpp::ir_pack::ExprUnaryFb(0u, 0u, 0u, 0u, 0xFFFF'FFFFu),
    };
    const auto expr_arena = svpp::ir_pack::CreateExprArenaSection(
        fbb, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, fbb.CreateVectorOfStructs(exprs), 0, 0, 0, 0,
        0, fbb.CreateVectorOfStructs(unaries));
    const auto proc = svpp::ir_pack::CreateSimProcessFb(
        fbb, 0u, 0u, 0xFFFF'FFFFu,
        static_cast<uint8_t>(svpp::ir::SimProcessKind::kContinuousAssign), 0u, 0, 0, 0xFFFF'FFFFu,
        0u);
    const auto procs = svpp::ir_pack::CreateProcessesSection(
        fbb, fbb.CreateVector(std::vector<flatbuffers::Offset<svpp::ir_pack::SimProcessFb>>{proc}));
    svpp::ir_pack::FinishIrPackBuffer(
        fbb, svpp::ir_pack::CreateIrPack(fbb, hdr, sp, 0, 0, 0, scopes, 0, 0, 0, 0, 0, expr_arena,
                                         0, 0, procs));
    const auto raw = WrapEnvelope(std::span<const uint8_t>(fbb.GetBufferPointer(), fbb.GetSize()));
    auto res = DeserializeSimDesignFromBuffer(raw);
    ASSERT_FALSE(res.has_value());
    EXPECT_EQ(res.error().code, ErrorCode::kIo);
  }

  // (c) StmtArena 2-node cycle: stmt[0] (Block{1}) -> stmt[1] (Block{0}).
  {
    flatbuffers::FlatBufferBuilder fbb(512);
    auto [hdr, sp, scopes] = make_base_sections(fbb);
    const std::vector<svpp::ir_pack::StmtHeaderFb> stmts = {
        svpp::ir_pack::StmtHeaderFb(2u, 0u, 0u, 0u, svpp::ir_pack::SourceLocFb(0u, 0u, 0u)),
        svpp::ir_pack::StmtHeaderFb(2u, 0u, 0u, 1u, svpp::ir_pack::SourceLocFb(0u, 0u, 0u)),
    };
    const auto b0 =
        svpp::ir_pack::CreateStmtBlockFb(fbb, 0u, fbb.CreateVector(std::vector<uint32_t>{1u}));
    const auto b1 =
        svpp::ir_pack::CreateStmtBlockFb(fbb, 0u, fbb.CreateVector(std::vector<uint32_t>{0u}));
    const auto stmt_arena = svpp::ir_pack::CreateStmtArenaSection(
        fbb, fbb.CreateVectorOfStructs(stmts), 0,
        fbb.CreateVector(std::vector<flatbuffers::Offset<svpp::ir_pack::StmtBlockFb>>{b0, b1}));
    const auto proc = svpp::ir_pack::CreateSimProcessFb(
        fbb, 0u, 0u, 0xFFFF'FFFFu, static_cast<uint8_t>(svpp::ir::SimProcessKind::kInitial), 0u, 0,
        0, 0u, 0xFFFF'FFFFu);
    const auto procs = svpp::ir_pack::CreateProcessesSection(
        fbb, fbb.CreateVector(std::vector<flatbuffers::Offset<svpp::ir_pack::SimProcessFb>>{proc}));
    svpp::ir_pack::FinishIrPackBuffer(
        fbb, svpp::ir_pack::CreateIrPack(fbb, hdr, sp, 0, 0, 0, scopes, 0, 0, 0, 0, 0, 0,
                                         stmt_arena, 0, procs));
    const auto raw = WrapEnvelope(std::span<const uint8_t>(fbb.GetBufferPointer(), fbb.GetSize()));
    auto res = DeserializeSimDesignFromBuffer(raw);
    ASSERT_FALSE(res.has_value());
    EXPECT_EQ(res.error().code, ErrorCode::kIo);
  }
}

// =============================================================================
// 6. Deep AST (>= 450 Nested Expressions & Statements) Lossless Round-Trip
// =============================================================================

TEST(SvppIrPackMmapTest, DeepAstExpressionsAndStatementsRoundTrip) {
  constexpr uint32_t kDepth = 460u;
  svpp::ir::SimDesign d;
  svpp::ir::SimScope sc;
  sc.id = ScopeId(0);
  sc.name = "deep_top";
  sc.full_path = "deep_top";
  sc.module_name = "deep_top";
  d.scopes.push_back(std::move(sc));

  auto expr = std::make_unique<svpp::ir::IrExpr>();
  expr->node = svpp::ir::ConstExpr{.value = Logic4::FromU64(32u, 99u)};
  for (uint32_t i = 0; i < kDepth; ++i) {
    auto wrap = std::make_unique<svpp::ir::IrExpr>();
    wrap->node =
        svpp::ir::UnaryIrExpr{.op = svpp::ir::IrUnaryOp::kBitNot, .operand = std::move(expr)};
    expr = std::move(wrap);
  }

  auto stmt = std::make_unique<svpp::ir::IrStmt>();
  stmt->node = svpp::ir::NopStmt{};
  for (uint32_t i = 0; i < kDepth; ++i) {
    auto blk = std::make_unique<svpp::ir::IrStmt>();
    svpp::ir::BlockIrStmt b;
    b.stmts.push_back(std::move(stmt));
    blk->node = std::move(b);
    stmt = std::move(blk);
  }

  svpp::ir::SimProcess p_expr;
  p_expr.id = ProcessId(0);
  p_expr.scope = ScopeId(0);
  p_expr.kind = svpp::ir::SimProcessKind::kContinuousAssign;
  p_expr.cont_rhs = std::move(expr);
  d.processes.push_back(std::move(p_expr));

  svpp::ir::SimProcess p_stmt;
  p_stmt.id = ProcessId(1);
  p_stmt.scope = ScopeId(0);
  p_stmt.kind = svpp::ir::SimProcessKind::kInitial;
  p_stmt.body = std::move(stmt);
  d.processes.push_back(std::move(p_stmt));

  ScopedTempDir tmp("deep_ast");
  const auto pack_path = tmp.dir / "deep_ast.svpack";
  ASSERT_TRUE(SaveSimDesignPack(d, pack_path, "deep_fp").has_value());

  auto view = MappedSimDesignView::Open(pack_path, "deep_fp");
  ASSERT_TRUE(view.has_value()) << view.error().Format();
  auto restored = view->Hydrate();
  ASSERT_TRUE(restored.has_value()) << restored.error().Format();
  ASSERT_EQ(restored->processes.size(), 2u);

  // Verify exact expression nesting depth & leaf value.
  const svpp::ir::IrExpr* cur_e = restored->processes[0].cont_rhs.get();
  for (uint32_t i = 0; i < kDepth; ++i) {
    ASSERT_NE(cur_e, nullptr);
    const auto* un = std::get_if<svpp::ir::UnaryIrExpr>(&cur_e->node);
    ASSERT_NE(un, nullptr);
    cur_e = un->operand.get();
  }
  ASSERT_NE(cur_e, nullptr);
  const auto* leaf_c = std::get_if<svpp::ir::ConstExpr>(&cur_e->node);
  ASSERT_NE(leaf_c, nullptr);
  EXPECT_EQ(leaf_c->value.ToU64(), std::optional<uint64_t>(99u));

  // Verify exact statement nesting depth & leaf NopStmt.
  const svpp::ir::IrStmt* cur_s = restored->processes[1].body.get();
  for (uint32_t i = 0; i < kDepth; ++i) {
    ASSERT_NE(cur_s, nullptr);
    const auto* blk = std::get_if<svpp::ir::BlockIrStmt>(&cur_s->node);
    ASSERT_NE(blk, nullptr);
    ASSERT_EQ(blk->stmts.size(), 1u);
    cur_s = blk->stmts[0].get();
  }
  ASSERT_NE(cur_s, nullptr);
  EXPECT_TRUE(std::holds_alternative<svpp::ir::NopStmt>(cur_s->node));
}

// =============================================================================
// 7. Deterministic Bit-Exact Save(Load(Save(d))) & Legacy/Trailing Rejections
// =============================================================================

TEST(SvppIrPackMmapTest, DeterministicSaveLoadSaveAndLegacyTrailingRejections) {
  auto compiled = svpp::frontend::CompileString("det.sv", std::string(kSampleHierarchySv));
  ASSERT_TRUE(compiled.has_value()) << compiled.error().Format();

  ScopedTempDir tmp("det");
  const auto p1 = tmp.dir / "det1.ircache";
  const auto p2 = tmp.dir / "det2.ircache";

  auto m1 = SaveSimDesignCache(*compiled, p1, "det_fp");
  ASSERT_TRUE(m1.has_value()) << m1.error().Format();

  svpp::sim::IrCacheMetadata loaded_meta;
  auto loaded = LoadSimDesignCache(p1, "det_fp", &loaded_meta);
  ASSERT_TRUE(loaded.has_value()) << loaded.error().Format();
  EXPECT_EQ(loaded_meta.content_sha256, m1->content_sha256);
  EXPECT_EQ(loaded_meta.payload_bytes, m1->payload_bytes);

  auto m2 = SaveSimDesignCache(*loaded, p2, "det_fp");
  ASSERT_TRUE(m2.has_value()) << m2.error().Format();
  EXPECT_EQ(m2->content_sha256, m1->content_sha256);
  EXPECT_EQ(m2->payload_bytes, m1->payload_bytes);

  // Byte-for-byte on-disk equality.
  const auto bytes1 = ReadAllBytes(p1);
  const auto bytes2 = ReadAllBytes(p2);
  EXPECT_EQ(bytes1, bytes2);

  // Trailing byte appended to disk pack must be rejected.
  {
    std::vector<uint8_t> trailing = bytes1;
    trailing.push_back(0x00u);
    const auto trail_p = tmp.dir / "trailing.ircache";
    WriteBytes(trail_p, trailing);
    auto r1 = MappedSimDesignView::Open(trail_p, "det_fp");
    ASSERT_FALSE(r1.has_value());
    EXPECT_EQ(r1.error().code, ErrorCode::kIo);
    auto r2 = LoadSimDesignCache(trail_p, "det_fp");
    ASSERT_FALSE(r2.has_value());
    EXPECT_EQ(r2.error().code, ErrorCode::kIo);
  }

  // Legacy SVIR\x01 and SVIR\x02 files must both be rejected by MappedSimDesignView::Open.
  for (uint8_t legacy_ver : {uint8_t{0x01u}, uint8_t{0x02u}}) {
    std::vector<uint8_t> legacy(64u, 0u);
    legacy[0] = 'S';
    legacy[1] = 'V';
    legacy[2] = 'I';
    legacy[3] = 'R';
    legacy[4] = legacy_ver;
    const auto lp = tmp.dir / ("legacy_" + std::to_string(legacy_ver) + ".ircache");
    WriteBytes(lp, legacy);
    auto r1 = MappedSimDesignView::Open(lp);
    ASSERT_FALSE(r1.has_value());
    EXPECT_EQ(r1.error().code, ErrorCode::kIo);
    auto r2 = LoadSimDesignCache(lp);
    ASSERT_FALSE(r2.has_value());
    EXPECT_EQ(r2.error().code, ErrorCode::kIo);
  }
}

// =============================================================================
// 8. Empty Unaligned SVPK Envelope Does Not Trigger memcpy(nullptr, ..., 0)
// =============================================================================

TEST(SvppIrPackMmapTest, RejectsEmptyPayloadAtUnalignedOffsetSafely) {
  const auto empty_env = WrapEnvelope(std::span<const uint8_t>{});
  ASSERT_EQ(empty_env.size(), kIrPackEnvelopeBytes);

  std::vector<uint8_t> shifted(1u + empty_env.size(), 0xAAu);
  std::copy(empty_env.begin(), empty_env.end(), shifted.begin() + 1);
  const std::span<const uint8_t> unaligned_buf(shifted.data() + 1, empty_env.size());
  ASSERT_NE(reinterpret_cast<uintptr_t>(unaligned_buf.data()) % 16u, 0u);

  auto res = MappedSimDesignView::FromBuffer(unaligned_buf);
  ASSERT_FALSE(res.has_value());
  EXPECT_EQ(res.error().code, ErrorCode::kIo);

  auto raw_res =
      MappedSimDesignView::FromRawPayload(std::span<const uint8_t>(shifted.data() + 1, 0u));
  ASSERT_FALSE(raw_res.has_value());
  EXPECT_EQ(raw_res.error().code, ErrorCode::kIo);
}

// =============================================================================
// 9. Strict SectionVersionFb Header Validation Negative Cases
// =============================================================================

TEST(SvppIrPackMmapTest, RejectsInvalidSectionVersionEntries) {
  auto build_with_sections = [](const std::vector<svpp::ir_pack::SectionVersionFb>& secs) {
    flatbuffers::FlatBufferBuilder fbb(512);
    const auto hdr = svpp::ir_pack::CreateIrPackHeader(
        fbb, kIrPackContainerVersion, kIrCacheSchemaVersion, kIrCacheLayoutFingerprint,
        fbb.CreateString("sec_neg_fp"), -9, -9, fbb.CreateVectorOfStructs(secs));
    const std::vector<uint8_t> sp_blob = {'t'};
    const std::vector<uint32_t> sp_offs = {0u, 0u, 1u};
    const auto sp = svpp::ir_pack::CreateStringPoolSection(fbb, fbb.CreateVector(sp_blob),
                                                           fbb.CreateVector(sp_offs));
    svpp::ir_pack::FinishIrPackBuffer(fbb, svpp::ir_pack::CreateIrPack(fbb, hdr, sp));
    return WrapEnvelope(std::span<const uint8_t>(fbb.GetBufferPointer(), fbb.GetSize()));
  };

  // (a) section_id == 0 is invalid.
  {
    const auto raw = build_with_sections({svpp::ir_pack::SectionVersionFb(0u, 1u, 0u, 0u)});
    auto res = MappedSimDesignView::FromBuffer(raw, "sec_neg_fp");
    ASSERT_FALSE(res.has_value());
    EXPECT_EQ(res.error().code, ErrorCode::kIo);
  }

  // (b) Duplicate known section_id (1..31).
  {
    const auto raw = build_with_sections({
        svpp::ir_pack::SectionVersionFb(7u, 1u, 1u, 0u),
        svpp::ir_pack::SectionVersionFb(7u, 1u, 1u, 0u),
    });
    auto res = MappedSimDesignView::FromBuffer(raw, "sec_neg_fp");
    ASSERT_FALSE(res.has_value());
    EXPECT_EQ(res.error().code, ErrorCode::kIo);
  }

  // (c) Duplicate extended section_id (>= 32).
  {
    const auto raw = build_with_sections({
        svpp::ir_pack::SectionVersionFb(99u, 1u, 0u, 0u),
        svpp::ir_pack::SectionVersionFb(99u, 1u, 0u, 0u),
    });
    auto res = MappedSimDesignView::FromBuffer(raw, "sec_neg_fp");
    ASSERT_FALSE(res.has_value());
    EXPECT_EQ(res.error().code, ErrorCode::kIo);
  }

  // (d) min_reader_version > writer_version.
  {
    const auto raw = build_with_sections({svpp::ir_pack::SectionVersionFb(7u, 0u, 1u, 0u)});
    auto res = MappedSimDesignView::FromBuffer(raw, "sec_neg_fp");
    ASSERT_FALSE(res.has_value());
    EXPECT_EQ(res.error().code, ErrorCode::kIo);
  }

  // (e) sections->size() > 256.
  {
    std::vector<svpp::ir_pack::SectionVersionFb> too_many;
    too_many.reserve(257u);
    for (uint16_t sid = 1u; sid <= 257u; ++sid) {
      too_many.emplace_back(sid, 1u, 0u, 0u);
    }
    const auto raw = build_with_sections(too_many);
    auto res = MappedSimDesignView::FromBuffer(raw, "sec_neg_fp");
    ASSERT_FALSE(res.has_value());
    EXPECT_EQ(res.error().code, ErrorCode::kIo);
  }
}

// =============================================================================
// 10. Strict StringPoolSection CSR Invariant Checks
// =============================================================================

TEST(SvppIrPackMmapTest, RejectsMalformedStringPoolCsrOffsets) {
  auto build_with_sp = [](const std::vector<uint8_t>& blob,
                          std::optional<std::vector<uint32_t>> offs) {
    flatbuffers::FlatBufferBuilder fbb(256);
    const auto hdr = svpp::ir_pack::CreateIrPackHeader(
        fbb, kIrPackContainerVersion, kIrCacheSchemaVersion, kIrCacheLayoutFingerprint,
        fbb.CreateString("sp_neg_fp"), -9, -9);
    const auto blob_off = fbb.CreateVector(blob);
    const flatbuffers::Offset<flatbuffers::Vector<uint32_t>> offs_off =
        offs.has_value() ? fbb.CreateVector(*offs) : 0;
    const auto sp = svpp::ir_pack::CreateStringPoolSection(fbb, blob_off, offs_off);
    svpp::ir_pack::FinishIrPackBuffer(fbb, svpp::ir_pack::CreateIrPack(fbb, hdr, sp));
    return WrapEnvelope(std::span<const uint8_t>(fbb.GetBufferPointer(), fbb.GetSize()));
  };

  // (a) Non-monotonic offsets: {0, 2, 1, 2}.
  {
    const auto raw = build_with_sp({'a', 'b'}, std::vector<uint32_t>{0u, 2u, 1u, 2u});
    auto res = MappedSimDesignView::FromBuffer(raw, "sp_neg_fp");
    ASSERT_FALSE(res.has_value());
    EXPECT_EQ(res.error().code, ErrorCode::kIo);
  }

  // (b) offsets[0] != 0.
  {
    const auto raw = build_with_sp({'a', 'b'}, std::vector<uint32_t>{1u, 2u});
    auto res = MappedSimDesignView::FromBuffer(raw, "sp_neg_fp");
    ASSERT_FALSE(res.has_value());
    EXPECT_EQ(res.error().code, ErrorCode::kIo);
  }

  // (c) offsets.back() < blob.size().
  {
    const auto raw = build_with_sp({'a', 'b'}, std::vector<uint32_t>{0u, 1u});
    auto res = MappedSimDesignView::FromBuffer(raw, "sp_neg_fp");
    ASSERT_FALSE(res.has_value());
    EXPECT_EQ(res.error().code, ErrorCode::kIo);
  }

  // (d) offsets.back() > blob.size().
  {
    const auto raw = build_with_sp({'a'}, std::vector<uint32_t>{0u, 2u});
    auto res = MappedSimDesignView::FromBuffer(raw, "sp_neg_fp");
    ASSERT_FALSE(res.has_value());
    EXPECT_EQ(res.error().code, ErrorCode::kIo);
  }

  // (e) Missing offsets with non-empty blob.
  {
    const auto raw = build_with_sp({'a'}, std::nullopt);
    auto res = MappedSimDesignView::FromBuffer(raw, "sp_neg_fp");
    ASSERT_FALSE(res.has_value());
    EXPECT_EQ(res.error().code, ErrorCode::kIo);
  }
}

// =============================================================================
// 11. Small-Input DAG Amplification DoS Caught by Hydrated Byte Budget
// =============================================================================

TEST(SvppIrPackMmapTest, RejectsSmallInputDagByteAmplificationWithoutOom) {
  constexpr uint32_t kLevels = 18u;
  constexpr size_t kLeafStrBytes = 64u * 1024u;  // 64 KiB * 2^18 = 16 GiB >> 2 GiB budget.

  flatbuffers::FlatBufferBuilder fbb(kLeafStrBytes + 2048u);
  const auto hdr = svpp::ir_pack::CreateIrPackHeader(
      fbb, kIrPackContainerVersion, kIrCacheSchemaVersion, kIrCacheLayoutFingerprint,
      fbb.CreateString("dag_amp_fp"), -9, -9);

  // StringPool: 0="", 1="t", 2=<64 KiB string>.
  std::vector<uint8_t> sp_blob;
  sp_blob.reserve(1u + kLeafStrBytes);
  sp_blob.push_back(static_cast<uint8_t>('t'));
  sp_blob.insert(sp_blob.end(), kLeafStrBytes, static_cast<uint8_t>('A'));
  const std::vector<uint32_t> sp_offs = {0u, 0u, 1u, static_cast<uint32_t>(sp_blob.size())};
  const auto sp = svpp::ir_pack::CreateStringPoolSection(fbb, fbb.CreateVector(sp_blob),
                                                         fbb.CreateVector(sp_offs));

  const std::vector<svpp::ir_pack::ScopeRowFb> sc_rows = {
      svpp::ir_pack::ScopeRowFb(0u, 0xFFFF'FFFFu, 1u, 1u, 1u, -9, -9, 0u, 0u, 0u, 0u, 0u, 0u, 0u,
                                0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u),
  };
  const auto scopes = svpp::ir_pack::CreateScopesSection(fbb, fbb.CreateVectorOfStructs(sc_rows));

  // expr[0] = StringConstExpr(str_id=2); expr[k] = BinaryIrExpr(lhs=k-1, rhs=k-1) for k=1..18.
  std::vector<svpp::ir_pack::ExprHeaderFb> exprs;
  exprs.reserve(kLevels + 1u);
  exprs.emplace_back(2u, 0u, 0u, 0u, 0u, 0xFFFF'FFFFu, svpp::ir_pack::SourceLocFb(0u, 0u, 0u));
  std::vector<svpp::ir_pack::ExprStringConstFb> str_consts = {
      svpp::ir_pack::ExprStringConstFb(2u),
  };
  std::vector<svpp::ir_pack::ExprBinaryFb> binaries;
  binaries.reserve(kLevels);
  for (uint32_t lvl = 1u; lvl <= kLevels; ++lvl) {
    const uint32_t payload_idx = lvl - 1u;
    exprs.emplace_back(7u, 0u, 0u, payload_idx, 32u, 0xFFFF'FFFFu,
                       svpp::ir_pack::SourceLocFb(0u, 0u, 0u));
    binaries.emplace_back(static_cast<uint8_t>(svpp::ir::IrBinaryOp::kAdd), 0u, 0u, lvl - 1u,
                          lvl - 1u);
  }
  const auto expr_arena = svpp::ir_pack::CreateExprArenaSection(
      fbb, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, fbb.CreateVectorOfStructs(exprs), 0,
      fbb.CreateVectorOfStructs(str_consts), 0, 0, 0, 0, fbb.CreateVectorOfStructs(binaries));

  const auto proc = svpp::ir_pack::CreateSimProcessFb(
      fbb, 0u, 0u, 0xFFFF'FFFFu, static_cast<uint8_t>(svpp::ir::SimProcessKind::kContinuousAssign),
      0u, 0, 0, 0xFFFF'FFFFu, kLevels);
  const auto procs = svpp::ir_pack::CreateProcessesSection(
      fbb, fbb.CreateVector(std::vector<flatbuffers::Offset<svpp::ir_pack::SimProcessFb>>{proc}));

  svpp::ir_pack::FinishIrPackBuffer(
      fbb, svpp::ir_pack::CreateIrPack(fbb, hdr, sp, 0, 0, 0, scopes, 0, 0, 0, 0, 0, expr_arena, 0,
                                       0, procs));
  const auto raw = WrapEnvelope(std::span<const uint8_t>(fbb.GetBufferPointer(), fbb.GetSize()));
  ASSERT_LT(raw.size(), 128u * 1024u);  // Tiny on-wire pack (~66 KiB).

  auto view = MappedSimDesignView::FromBuffer(raw, "dag_amp_fp");
  ASSERT_TRUE(view.has_value()) << view.error().Format();

  auto hydrated = view->Hydrate();
  ASSERT_FALSE(hydrated.has_value());
  EXPECT_EQ(hydrated.error().code, ErrorCode::kIo);
  EXPECT_NE(hydrated.error().message.find("byte budget"), std::string::npos)
      << hydrated.error().message;
}

TEST(SvppIrPackMmapTest, RejectsSharedHvlExtFanOutByteAmplificationWithoutOom) {
  // 1 SignalHvlExtFb with 65,536 uint32 offsets (256 KiB) referenced by 16,000 SignalCoreFb
  // entries would allocate 16,000 * 256 KiB = 4 GiB >> 2 GiB hydration byte budget.
  constexpr uint32_t kNumSignals = 16000u;
  constexpr uint32_t kNumOffsets = 65536u;

  flatbuffers::FlatBufferBuilder fbb(1024u * 1024u);
  const auto hdr = svpp::ir_pack::CreateIrPackHeader(
      fbb, kIrPackContainerVersion, kIrCacheSchemaVersion, kIrCacheLayoutFingerprint,
      fbb.CreateString("hvl_ext_amp_fp"), -9, -9);

  const std::vector<uint8_t> sp_blob = {'t', 's'};
  const std::vector<uint32_t> sp_offs = {0u, 0u, 1u, 2u};
  const auto sp = svpp::ir_pack::CreateStringPoolSection(fbb, fbb.CreateVector(sp_blob),
                                                         fbb.CreateVector(sp_offs));

  const std::vector<uint32_t> l4_words = {0u, 0u};
  const std::vector<svpp::ir_pack::Logic4DescFb> l4_entries = {
      svpp::ir_pack::Logic4DescFb(32u, 0u, 1u, 0u),
  };
  const auto l4_pool = svpp::ir_pack::CreateLogic4PoolSection(
      fbb, fbb.CreateVector(l4_words), fbb.CreateVectorOfStructs(l4_entries));

  const std::vector<svpp::ir_pack::ScopeRowFb> sc_rows = {
      svpp::ir_pack::ScopeRowFb(0u, 0xFFFF'FFFFu, 1u, 1u, 1u, -9, -9, 0u, 0u, 0u, 0u, 0u, 0u, 0u,
                                0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u),
  };
  const auto scopes = svpp::ir_pack::CreateScopesSection(fbb, fbb.CreateVectorOfStructs(sc_rows));

  const std::vector<uint32_t> eh_offsets(kNumOffsets, 0u);
  const auto hvl_ext = svpp::ir_pack::CreateSignalHvlExtFb(
      fbb, 0xFFFF'FFFFu, false, 0u, 0u, false, false, 0u, 0u, 0xFFFF'FFFFu, false, 0u, false, false,
      0u, 0u, false, false, 0u, 0u, 0u, 0, false, fbb.CreateVector(eh_offsets), 0);
  const std::vector<flatbuffers::Offset<svpp::ir_pack::SignalHvlExtFb>> hvl_exts = {hvl_ext};

  std::vector<svpp::ir_pack::SignalCoreFb> sig_rows;
  sig_rows.reserve(kNumSignals);
  for (uint32_t i = 0; i < kNumSignals; ++i) {
    sig_rows.emplace_back(i, 0u, 2u, 2u, 32u, 31, 0, 0u, 0u, 0u, 0u, 0u, 0xFFFF'FFFFu, 0xFFFF'FFFFu,
                          0u, svpp::ir_pack::SourceLocFb(0u, 0u, 0u));
  }
  const auto sigs = svpp::ir_pack::CreateSignalsSection(fbb, fbb.CreateVectorOfStructs(sig_rows),
                                                        fbb.CreateVector(hvl_exts), 0, 0);

  svpp::ir_pack::FinishIrPackBuffer(
      fbb, svpp::ir_pack::CreateIrPack(fbb, hdr, sp, 0, l4_pool, 0, scopes, 0, sigs));
  const auto raw = WrapEnvelope(std::span<const uint8_t>(fbb.GetBufferPointer(), fbb.GetSize()));

  auto view = MappedSimDesignView::FromBuffer(raw, "hvl_ext_amp_fp");
  ASSERT_TRUE(view.has_value()) << view.error().Format();

  auto hydrated = view->Hydrate();
  ASSERT_FALSE(hydrated.has_value());
  EXPECT_EQ(hydrated.error().code, ErrorCode::kIo);
  EXPECT_NE(hydrated.error().message.find("byte budget"), std::string::npos)
      << hydrated.error().message;
}

}  // namespace
