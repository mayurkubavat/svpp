/// @file svpp_derived_exec_cache_test.cpp
/// @brief Unit & wire-security tests for `CasStore`
///        `PutDerivedExecArtifact` / `LoadDerivedExecArtifact` persistence.

#include <gtest/gtest.h>

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#include "svpp/cache/cas_store.hpp"

namespace svpp::cache {
namespace {

class ScopedTempDir {
 public:
  explicit ScopedTempDir(std::string_view prefix) {
    static std::atomic<uint64_t> seq{0};
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    path_ = std::filesystem::temp_directory_path() /
            (std::string(prefix) + "_" + std::to_string(stamp) + "_" +
             std::to_string(seq.fetch_add(1, std::memory_order_relaxed)));
    std::error_code ec;
    (void)std::filesystem::create_directories(path_, ec);
  }
  ~ScopedTempDir() {
    std::error_code ec;
    (void)std::filesystem::remove_all(path_, ec);
  }
  [[nodiscard]] const std::filesystem::path& Path() const noexcept { return path_; }

 private:
  std::filesystem::path path_;
};

std::vector<uint8_t> ReadFileBytes(const std::filesystem::path& p) {
  std::ifstream in(p, std::ios::binary);
  return std::vector<uint8_t>((std::istreambuf_iterator<char>(in)),
                              std::istreambuf_iterator<char>());
}

void WriteFileBytes(const std::filesystem::path& p, std::span<const uint8_t> bytes) {
  std::ofstream out(p, std::ios::binary | std::ios::trunc);
  if (!bytes.empty()) {
    out.write(reinterpret_cast<const char*>(bytes.data()),
              static_cast<std::streamsize>(bytes.size()));
  }
}

std::vector<uint8_t> BuildSampleDerivedExecBytes(uint32_t padding_consts = 0u) {
  flatbuffers::FlatBufferBuilder fbb(1024u);

  const std::vector<uint32_t> proc_part = {0u, 1u, 0u, 1u};
  const std::vector<uint8_t> bits4 = {0x0Bu};
  const std::vector<uint8_t> bits2 = {0x01u};
  const std::vector<uint32_t> proc_cost = {10u, 20u, 30u, 40u};
  const std::vector<uint32_t> comb_lvl = {0u, 1u, 0xFFFFFFFFu, 0u};

  const auto pp = CreatePartitionPlanFb(
      fbb, /*num_partitions=*/2u, fbb.CreateVector(proc_part), fbb.CreateVector(bits4),
      fbb.CreateVector(bits4), fbb.CreateVector(bits4), fbb.CreateVector(bits4),
      fbb.CreateVector(bits4), fbb.CreateVector(bits2), fbb.CreateVector(bits4),
      fbb.CreateVector(bits4), fbb.CreateVector(bits4), fbb.CreateVector(bits2),
      fbb.CreateVector(bits2), /*design_has_procedural_force=*/true, fbb.CreateVector(proc_cost),
      fbb.CreateVector(comb_lvl), /*max_comb_level=*/1u, /*has_disjoint_parallel_commit=*/true);

  std::vector<BcInstFb> code;
  code.emplace_back(uint8_t{1u}, uint8_t{0u}, uint8_t{32u}, uint8_t{0u}, uint16_t{0u}, uint16_t{0u},
                    uint16_t{0u}, uint16_t{0u});
  code.emplace_back(uint8_t{26u}, uint8_t{0u}, uint8_t{32u}, uint8_t{2u}, uint16_t{0u},
                    uint16_t{0u}, uint16_t{0u}, uint16_t{0u});

  std::vector<BcRegFb> consts;
  consts.emplace_back(0xDEADBEEFULL, 0u);
  for (uint32_t i = 0u; i < padding_consts; ++i) {
    consts.emplace_back(0x1111222233334444ULL ^ static_cast<uint64_t>(i),
                        static_cast<uint64_t>(i & 0xFFu));
  }

  std::vector<BcSliceMetaFb> slices;
  slices.emplace_back(0, 0, uint8_t{32u}, uint8_t{8u}, uint8_t{32u}, uint8_t{0x06u});

  std::vector<BcWideConstSliceMetaFb> wc_slices;
  wc_slices.emplace_back(64u, uint16_t{0u}, uint8_t{32u}, uint8_t{0u}, uint8_t{32u}, uint8_t{1u});

  std::vector<BcWideDynSliceMetaFb> wd_slices;
  wd_slices.emplace_back(0, 128, 0, 0, 0, uint16_t{0u}, uint8_t{16u}, uint8_t{32u}, uint8_t{0x04u});

  std::vector<BcArrConstReadMetaFb> ac_reads;
  ac_reads.emplace_back(3u, uint16_t{0u}, uint16_t{0u});

  std::array<uint16_t, 8> idx_regs{1u, 2u, 0u, 0u, 0u, 0u, 0u, 0u};
  std::array<uint8_t, 8> idx_widths{32u, 16u, 0u, 0u, 0u, 0u, 0u, 0u};
  std::vector<BcArrReadMetaFb> ad_reads;
  ad_reads.emplace_back(uint16_t{0u}, uint8_t{2u}, uint8_t{0x01u},
                        std::span<const uint16_t, 8>(idx_regs),
                        std::span<const uint8_t, 8>(idx_widths));

  std::vector<BcInsideRangeMetaFb> inside_r;
  inside_r.emplace_back(uint16_t{0u}, uint8_t{8u}, uint8_t{8u}, uint8_t{8u}, uint8_t{0u});

  const std::vector<uint32_t> sig_refs = {0u};
  std::vector<BcSigMetaFb> sig_metas;
  sig_metas.emplace_back(uint8_t{32u}, uint8_t{2u});

  const std::vector<uint32_t> wsig_refs = {1u};
  std::vector<BcWideSigMetaFb> wsig_metas;
  wsig_metas.emplace_back(128u);

  const std::vector<uint32_t> arr_refs = {0u};
  std::vector<BcArrayMetaFb> arr_metas;
  arr_metas.emplace_back(uint8_t{16u}, uint8_t{2u}, uint8_t{1u}, uint8_t{0u}, 0u);
  std::vector<BcArrayDimFb> arr_dims;
  arr_dims.emplace_back(0, 7, 8u);
  std::vector<BcLocalMetaFb> loc_metas;
  loc_metas.emplace_back(uint8_t{32u}, uint8_t{3u});

  std::vector<flatbuffers::Offset<BcProgramFb>> progs;
  progs.push_back(CreateBcProgramFb(
      fbb, fbb.CreateVectorOfStructs(code), fbb.CreateVectorOfStructs(consts),
      fbb.CreateVectorOfStructs(slices), fbb.CreateVectorOfStructs(wc_slices),
      fbb.CreateVectorOfStructs(wd_slices), fbb.CreateVectorOfStructs(ac_reads),
      fbb.CreateVectorOfStructs(ad_reads), fbb.CreateVectorOfStructs(inside_r),
      fbb.CreateVector(sig_refs), fbb.CreateVectorOfStructs(sig_metas), fbb.CreateVector(wsig_refs),
      fbb.CreateVectorOfStructs(wsig_metas), fbb.CreateVector(arr_refs),
      fbb.CreateVectorOfStructs(arr_metas), fbb.CreateVectorOfStructs(arr_dims),
      fbb.CreateVectorOfStructs(loc_metas), /*written_local_mask=*/1u, /*num_regs=*/4u,
      /*num_locals=*/1u, /*flags=*/0x08u));

  const std::vector<uint32_t> t2p = {0u};
  const std::vector<uint32_t> p2p = {0u, 0xFFFFFFFFu, 0u, 0xFFFFFFFFu};
  const std::vector<uint32_t> z4 = {0u, 0u, 0u, 0u};
  const std::vector<uint32_t> cnt4 = {1u, 0u, 1u, 0u};
  std::vector<BcSigBindingFb> all_b;
  all_b.emplace_back(0u, 0u, 0xFFFFFFFFULL, uint8_t{32u}, uint8_t{2u});
  std::vector<BcWideSigBindingFb> all_wb;
  all_wb.emplace_back(1u, 128u, 1u);
  std::vector<BcArrayBindingFb> all_ab;
  all_ab.emplace_back(0u, 8u, 0xFFFFULL, uint8_t{16u}, uint8_t{2u});

  const auto tb = CreateTemplateBytecodeFb(
      fbb, fbb.CreateVector(progs), fbb.CreateVector(t2p), fbb.CreateVector(p2p),
      fbb.CreateVector(z4), fbb.CreateVector(cnt4), fbb.CreateVectorOfStructs(all_b),
      fbb.CreateVector(z4), fbb.CreateVector(cnt4), fbb.CreateVectorOfStructs(all_wb),
      fbb.CreateVector(z4), fbb.CreateVector(cnt4), fbb.CreateVectorOfStructs(all_ab),
      /*compiled_template_programs=*/1u, /*compiled_standalone_fallbacks=*/0u,
      /*compiled_process_count=*/2u);

  std::vector<SvaFastMetaFb> sva;
  sva.emplace_back(uint8_t{2u}, uint8_t{0x03u}, uint8_t{1u}, uint8_t{0u}, 0u, 0x10u);

  const std::string dhex = Blake3Stream::HashBytes("sample_design_v1").ToHex();
  const std::string fhex = Blake3Stream::HashBytes("sample_flags_v1").ToHex();
  const auto root = CreateDerivedExecArtifactDirect(
      fbb, "svpp.derived_exec/1", 0xCAFEBABE12345678ULL, dhex.c_str(), fhex.c_str(),
      /*signal_count=*/2u, /*array_count=*/1u, /*process_count=*/4u, /*template_count=*/1u,
      /*subprogram_count=*/2u, /*assertion_count=*/1u, /*total_signal_words=*/5u,
      /*total_array_words=*/8u, pp, tb, &sva);
  FinishDerivedExecArtifactBuffer(fbb, root);
  return {fbb.GetBufferPointer(), fbb.GetBufferPointer() + fbb.GetSize()};
}

TEST(DerivedExecCacheStoreTest, PutLoadRoundTripAndMoveSemantics) {
  ScopedTempDir tmp("svpp_derived_exec_rt");
  CasStore cas(tmp.Path());

  const Blake3Digest key = Blake3Stream::HashBytes("derived_exec_rt_key");
  const std::vector<uint8_t> fb_bytes = BuildSampleDerivedExecBytes();

  // Miss before Put.
  const auto miss = cas.LoadDerivedExecArtifact(key);
  ASSERT_TRUE(miss.has_value()) << miss.error().Format();
  EXPECT_FALSE(miss->has_value());

  // Reject malformed FlatBuffers on Put.
  const std::vector<uint8_t> bad_fb = {0xFFu, 0xFFu, 0xFFu, 0xFFu, 0x01u, 0x02u};
  EXPECT_FALSE(cas.PutDerivedExecArtifact(key, bad_fb).has_value());

  // Store valid artifact and reload.
  ASSERT_TRUE(cas.PutDerivedExecArtifact(key, fb_bytes).has_value());

  auto loaded_res = cas.LoadDerivedExecArtifact(key);
  ASSERT_TRUE(loaded_res.has_value()) << loaded_res.error().Format();
  ASSERT_TRUE(loaded_res->has_value());

  // Verify move preserves root pointer validity.
  LoadedDerivedExecArtifact moved(std::move(**loaded_res));
  ASSERT_NE(moved.Root(), nullptr);
  EXPECT_EQ(moved->schema_tag()->string_view(), "svpp.derived_exec/1");
  EXPECT_EQ(moved->derived_abi_version(), 0xCAFEBABE12345678ULL);
  EXPECT_EQ(moved->signal_count(), 2u);
  EXPECT_EQ(moved->process_count(), 4u);
  ASSERT_NE(moved->partition_plan(), nullptr);
  EXPECT_EQ(moved->partition_plan()->num_partitions(), 2u);
  EXPECT_TRUE(moved->partition_plan()->design_has_procedural_force());
  ASSERT_NE(moved->template_bytecode(), nullptr);
  ASSERT_EQ(moved->template_bytecode()->programs()->size(), 1u);
  const BcProgramFb* prog = moved->template_bytecode()->programs()->Get(0);
  ASSERT_EQ(prog->arr_read_metas()->size(), 1u);
  EXPECT_EQ(prog->arr_read_metas()->Get(0)->idx_regs()->Get(0), 1u);
  EXPECT_EQ(prog->arr_read_metas()->Get(0)->idx_regs()->Get(1), 2u);
  EXPECT_EQ(prog->arr_read_metas()->Get(0)->idx_widths()->Get(1), 16u);
  ASSERT_NE(moved->sva_fast_meta(), nullptr);
  ASSERT_EQ(moved->sva_fast_meta()->size(), 1u);
  EXPECT_EQ(moved->sva_fast_meta()->Get(0)->clock_key(), 0x10u);
}

TEST(DerivedExecCacheStoreTest, WireSecurityCorruptionAndTruncationReturnCleanMiss) {
  ScopedTempDir tmp("svpp_derived_exec_corrupt");
  CasStore cas(tmp.Path());

  const Blake3Digest key = Blake3Stream::HashBytes("derived_exec_corrupt_key");
  const std::vector<uint8_t> fb_bytes = BuildSampleDerivedExecBytes();
  ASSERT_TRUE(cas.PutDerivedExecArtifact(key, fb_bytes).has_value());

  const std::filesystem::path entry_path =
      cas.EntryPath(kDerivedExecCacheNamespace, key, kDerivedExecCacheExt);
  ASSERT_TRUE(std::filesystem::is_regular_file(entry_path));
  const std::vector<uint8_t> clean_disk = ReadFileBytes(entry_path);
  ASSERT_GT(clean_disk.size(), kFlatBufferEnvelopeBytes + 4u);

  // 1. Bit-flip in envelope magic (bytes 0..7), payload length (8..15), BLAKE3 digest (16..47),
  //    and compressed Zstd payload (48..end) must all return clean std::nullopt.
  const std::vector<size_t> flip_offsets = {
      0u, 4u, 8u, 15u, 16u, 31u, 47u, kFlatBufferEnvelopeBytes, clean_disk.size() - 1u,
  };
  for (size_t off : flip_offsets) {
    std::vector<uint8_t> tampered = clean_disk;
    tampered[off] ^= 0x01u;
    WriteFileBytes(entry_path, tampered);
    const auto res = cas.LoadDerivedExecArtifact(key);
    ASSERT_TRUE(res.has_value()) << "offset=" << off << " err=" << res.error().Format();
    EXPECT_FALSE(res->has_value()) << "expected clean miss for bit flip at offset " << off;
  }

  // 2. Truncation inside header and inside compressed payload -> clean miss.
  for (size_t trunc_len : {size_t{0u}, size_t{16u}, kFlatBufferEnvelopeBytes,
                           kFlatBufferEnvelopeBytes + 2u, clean_disk.size() - 1u}) {
    WriteFileBytes(entry_path, std::span<const uint8_t>(clean_disk.data(), trunc_len));
    const auto res = cas.LoadDerivedExecArtifact(key);
    ASSERT_TRUE(res.has_value());
    EXPECT_FALSE(res->has_value()) << "expected clean miss for truncation len=" << trunc_len;
  }

  // 3. Valid BLAKE3 envelope wrapping corrupt Zstd bytes -> clean miss (caught by ZstdDecompress).
  {
    const std::vector<uint8_t> bad_zstd = {0xDEu, 0xADu, 0xBEu, 0xEFu, 0x00u, 0x11u, 0x22u, 0x33u};
    WriteFileBytes(entry_path, WrapFlatBufferEnvelope(bad_zstd));
    const auto res = cas.LoadDerivedExecArtifact(key);
    ASSERT_TRUE(res.has_value());
    EXPECT_FALSE(res->has_value());
  }

  // 4. Valid BLAKE3 envelope wrapping valid Zstd of corrupt FlatBuffers -> clean miss.
  {
    const std::vector<uint8_t> bad_fb = {0x7Fu, 0x00u, 0x00u, 0x00u, 0xFFu, 0xFFu, 0xFFu, 0xFFu};
    const auto comp = ZstdCompress(bad_fb);
    ASSERT_TRUE(comp.has_value());
    WriteFileBytes(entry_path, WrapFlatBufferEnvelope(*comp));
    const auto res = cas.LoadDerivedExecArtifact(key);
    ASSERT_TRUE(res.has_value());
    EXPECT_FALSE(res->has_value());
  }

  // 5. Restoring clean bytes recovers hit cleanly.
  WriteFileBytes(entry_path, clean_disk);
  const auto recovered = cas.LoadDerivedExecArtifact(key);
  ASSERT_TRUE(recovered.has_value());
  EXPECT_TRUE(recovered->has_value());
}

TEST(DerivedExecCacheStoreTest, DecompressionBombCapReturnsCleanMiss) {
  ScopedTempDir tmp("svpp_derived_exec_bomb");
  CasStore cas(tmp.Path());

  const Blake3Digest key = Blake3Stream::HashBytes("derived_exec_bomb_key");
  // Build a highly compressible ~64 KiB+ FlatBuffers payload.
  const std::vector<uint8_t> fb_bytes = BuildSampleDerivedExecBytes(/*padding_consts=*/4096u);
  ASSERT_GT(fb_bytes.size(), 32768u);
  ASSERT_TRUE(cas.PutDerivedExecArtifact(key, fb_bytes).has_value());

  // Enforcing max_output_bytes below uncompressed size must reject cleanly as a cache miss.
  const auto capped = cas.LoadDerivedExecArtifact(key, /*max_output_bytes=*/fb_bytes.size() - 1u);
  ASSERT_TRUE(capped.has_value()) << capped.error().Format();
  EXPECT_FALSE(capped->has_value());

  // Exact uncompressed size succeeds.
  const auto exact = cas.LoadDerivedExecArtifact(key, /*max_output_bytes=*/fb_bytes.size());
  ASSERT_TRUE(exact.has_value()) << exact.error().Format();
  ASSERT_TRUE(exact->has_value());
  EXPECT_EQ((*exact)->PayloadSpan().size(), fb_bytes.size());
}

}  // namespace
}  // namespace svpp::cache
