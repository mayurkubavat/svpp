#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#ifndef _WIN32
#include <sys/stat.h>
#endif

#include "svpp/cache/cas_store.hpp"

namespace svpp::cache {
namespace {

std::filesystem::path MakeUniqueTempDir(std::string_view prefix) {
  static std::atomic<uint64_t> seq{0};
  const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
  const auto dir = std::filesystem::temp_directory_path() /
                   (std::string(prefix) + "_" + std::to_string(stamp) + "_" +
                    std::to_string(seq.fetch_add(1, std::memory_order_relaxed)));
  std::error_code ec;
  (void)std::filesystem::create_directories(dir, ec);
  return dir;
}

class ScopedTempDir {
 public:
  explicit ScopedTempDir(std::string_view prefix) : path_(MakeUniqueTempDir(prefix)) {}
  ~ScopedTempDir() {
    std::error_code ec;
    (void)std::filesystem::remove_all(path_, ec);
  }
  [[nodiscard]] const std::filesystem::path& Path() const noexcept { return path_; }

 private:
  std::filesystem::path path_;
};

void SetEnvVar(const char* name, const char* value) {
#ifdef _WIN32
  if (value == nullptr) {
    (void)_putenv_s(name, "");
  } else {
    (void)_putenv_s(name, value);
  }
#else
  if (value == nullptr) {
    (void)::unsetenv(name);
  } else {
    (void)::setenv(name, value, 1);
  }
#endif
}

class ScopedEnvGuard {
 public:
  explicit ScopedEnvGuard(std::string name) : name_(std::move(name)) {
    const char* cur = std::getenv(name_.c_str());
    if (cur != nullptr) {
      original_ = std::string(cur);
    }
  }
  ~ScopedEnvGuard() {
    if (original_.has_value()) {
      SetEnvVar(name_.c_str(), original_->c_str());
    } else {
      SetEnvVar(name_.c_str(), nullptr);
    }
  }
  void Set(const char* val) const { SetEnvVar(name_.c_str(), val); }
  void Unset() const { SetEnvVar(name_.c_str(), nullptr); }

 private:
  std::string name_;
  std::optional<std::string> original_;
};

std::vector<uint8_t> MakeBlake3OfficialInput(size_t len) {
  std::vector<uint8_t> out(len);
  for (size_t i = 0; i < len; ++i) {
    out[i] = static_cast<uint8_t>(i % 251u);
  }
  return out;
}

std::vector<uint8_t> BuildSampleDepManifestBytes(const Blake3Digest& base_key,
                                                 const Blake3Digest& artifact_key) {
  flatbuffers::FlatBufferBuilder fbb(512);

  const std::string dep_hex = Blake3Stream::HashBytes("module top; endmodule").ToHex();
  const std::string dir_hex = Blake3Stream::HashBytes("rtl_listing_v1").ToHex();

  std::vector<flatbuffers::Offset<DepFileEntry>> dep_files;
  dep_files.push_back(CreateDepFileEntryDirect(fbb, "/proj/rtl/top.sv", dep_hex.c_str(),
                                               /*size_bytes=*/4096u, /*mtime_ns=*/1700000000123LL));
  dep_files.push_back(CreateDepFileEntryDirect(fbb, "/proj/rtl/pkg.sv", dep_hex.c_str(),
                                               /*size_bytes=*/1024u, /*mtime_ns=*/1700000000456LL));

  std::vector<flatbuffers::Offset<LibDirSnapshot>> lib_dirs;
  lib_dirs.push_back(
      CreateLibDirSnapshotDirect(fbb, "/proj/rtl/lib", /*entry_count=*/12u, dir_hex.c_str()));

  std::vector<flatbuffers::Offset<flatbuffers::String>> defined_units;
  defined_units.push_back(fbb.CreateString("top"));
  defined_units.push_back(fbb.CreateString("alu_pkg"));

  std::vector<flatbuffers::Offset<flatbuffers::String>> imported_pkgs;
  imported_pkgs.push_back(fbb.CreateString("uvm_pkg"));

  const std::string base_hex = base_key.ToHex();
  const std::string art_hex = artifact_key.ToHex();

  const auto root = CreateDepManifestDirect(fbb, "svpp.dep_manifest/1", base_hex.c_str(),
                                            art_hex.c_str(), /*artifact_kind=*/2u, &dep_files,
                                            &lib_dirs, &defined_units, &imported_pkgs,
                                            /*interface_hash_lo=*/0x0123456789ABCDEFULL,
                                            /*interface_hash_hi=*/0xFEDCBA9876543210ULL);
  FinishDepManifestBuffer(fbb, root);

  const uint8_t* ptr = fbb.GetBufferPointer();
  return std::vector<uint8_t>(ptr, ptr + fbb.GetSize());
}

TEST(Blake3Test, OfficialVectorsStreamingParityAndHashFile) {
  // Official BLAKE3 test vectors (empty, "abc", and i % 251 inputs at 1024, 1025, 2048 B).
  EXPECT_EQ(Blake3Stream::HashBytes(std::string_view("")).ToHex(),
            "af1349b9f5f9a1a6a0404dea36dcc9499bcb25c9adc112b7cc9a93cae41f3262");
  EXPECT_EQ(Blake3Stream::HashBytes(std::string_view("abc")).ToHex(),
            "6437b3ac38465133ffb63b75273a8db548c558465d79db03fd359c6cd5bd9d85");

  const std::vector<uint8_t> in_1024 = MakeBlake3OfficialInput(1024);
  const std::vector<uint8_t> in_1025 = MakeBlake3OfficialInput(1025);
  const std::vector<uint8_t> in_2048 = MakeBlake3OfficialInput(2048);

  const Blake3Digest d1024 = Blake3Stream::HashBytes(in_1024);
  const Blake3Digest d1025 = Blake3Stream::HashBytes(in_1025);
  const Blake3Digest d2048 = Blake3Stream::HashBytes(in_2048);

  EXPECT_EQ(d1024.ToHex(), "42214739f095a406f3fc83deb889744ac00df831c10daa55189b5d121c855af7");
  EXPECT_EQ(d1025.ToHex(), "d00278ae47eb27b34faecf67b4fe263f82d5412916c1ffd97c8cb7fb814b8444");
  EXPECT_EQ(d2048.ToHex(), "e776b6028c7cd22a4d0ba182a8bf62205d2ef576467e838ed6f2529b85fba24a");

  // Streaming chunked updates match one-shot digest across chunk boundaries.
  Blake3Stream stream;
  const std::span<const uint8_t> span_2048(in_2048);
  stream.Update(span_2048.subspan(0, 17));
  stream.Update(span_2048.subspan(17, 1007));
  stream.Update(span_2048.subspan(1024, 1));
  stream.Update(span_2048.subspan(1025));
  EXPECT_EQ(stream.Finalize(), d2048);

  // Hex encode/decode parity and rejection of invalid hex.
  const auto parsed = Blake3Digest::FromHex(d2048.ToHex());
  ASSERT_TRUE(parsed.has_value());
  EXPECT_EQ(*parsed, d2048);
  EXPECT_FALSE(Blake3Digest::FromHex("deadbeef").has_value());
  EXPECT_FALSE(Blake3Digest::FromHex(std::string(64, 'z')).has_value());

  // Length-prefixed framing distinguishes ("ab", "c") from ("a", "bc").
  Blake3Stream s1;
  s1.UpdateLenPrefixed("ab");
  s1.UpdateLenPrefixed("c");
  Blake3Stream s2;
  s2.UpdateLenPrefixed("a");
  s2.UpdateLenPrefixed("bc");
  EXPECT_NE(s1.Finalize(), s2.Finalize());

  // HashFile matches HashBytes on disk and fails cleanly on missing file.
  ScopedTempDir tmp("svpp_blake3_test");
  const auto file_path = tmp.Path() / "vec_2048.bin";
  {
    std::ofstream out(file_path, std::ios::binary);
    out.write(reinterpret_cast<const char*>(in_2048.data()),
              static_cast<std::streamsize>(in_2048.size()));
  }
  const auto file_digest = Blake3Stream::HashFile(file_path);
  ASSERT_TRUE(file_digest.has_value()) << file_digest.error().Format();
  EXPECT_EQ(*file_digest, d2048);
  EXPECT_FALSE(Blake3Stream::HashFile(tmp.Path() / "does_not_exist.bin").has_value());
}

TEST(ZstdTest, CompressDecompressEdgeCasesAndCap) {
  // 1. Empty payload.
  {
    const auto comp = ZstdCompress(std::span<const uint8_t>{});
    ASSERT_TRUE(comp.has_value()) << comp.error().Format();
    const auto dec = ZstdDecompress(*comp);
    ASSERT_TRUE(dec.has_value()) << dec.error().Format();
    EXPECT_TRUE(dec->empty());
  }

  // 2. Tiny payload.
  {
    const std::string tiny = "svpp-cas-ok";
    const std::span<const uint8_t> raw(reinterpret_cast<const uint8_t*>(tiny.data()), tiny.size());
    const auto comp = ZstdCompress(raw);
    ASSERT_TRUE(comp.has_value()) << comp.error().Format();
    const auto dec = ZstdDecompress(*comp);
    ASSERT_TRUE(dec.has_value()) << dec.error().Format();
    ASSERT_EQ(dec->size(), tiny.size());
    EXPECT_EQ(std::string_view(reinterpret_cast<const char*>(dec->data()), dec->size()), tiny);
  }

  // 3. 1 MiB structured payload + max_output_bytes cap rejection.
  {
    constexpr size_t kSize = 1024ULL * 1024ULL;
    std::vector<uint8_t> payload(kSize);
    for (size_t i = 0; i < kSize; ++i) {
      payload[i] = static_cast<uint8_t>((i / 16u) ^ (i & 0x0Fu));
    }
    const auto comp = ZstdCompress(payload, 3);
    ASSERT_TRUE(comp.has_value()) << comp.error().Format();
    EXPECT_LT(comp->size(), payload.size());

    const auto dec = ZstdDecompress(*comp);
    ASSERT_TRUE(dec.has_value()) << dec.error().Format();
    EXPECT_EQ(*dec, payload);

    const auto capped = ZstdDecompress(*comp, kSize - 1u);
    ASSERT_FALSE(capped.has_value());
    EXPECT_EQ(capped.error().code, ErrorCode::kResourceLimit);

    // Corrupt frame and truncated frame fail gracefully.
    std::vector<uint8_t> truncated(comp->begin(),
                                   comp->begin() + static_cast<std::ptrdiff_t>(comp->size() / 2));
    EXPECT_FALSE(ZstdDecompress(truncated).has_value());

    // Single-bit flip in the compressed Zstd checksum trailer fails verification cleanly.
    std::vector<uint8_t> bitflipped = *comp;
    bitflipped.back() ^= 0x01u;
    EXPECT_FALSE(ZstdDecompress(bitflipped).has_value());

    std::vector<uint8_t> garbage = {0x00u, 0x11u, 0x22u, 0x33u, 0x44u, 0x55u, 0x66u, 0x77u};
    EXPECT_FALSE(ZstdDecompress(garbage).has_value());
    EXPECT_FALSE(ZstdDecompress(std::span<const uint8_t>{}).has_value());
  }
}

TEST(MappedFileTest, NormalEmptyAndMissingFiles) {
  ScopedTempDir tmp("svpp_mmap_test");

  // Normal non-empty file.
  const auto normal_path = tmp.Path() / "hello.bin";
  const std::string content = "mapped-payload-0123456789";
  {
    std::ofstream out(normal_path, std::ios::binary);
    out.write(content.data(), static_cast<std::streamsize>(content.size()));
  }
  auto mapped = MappedFile::OpenReadOnly(normal_path);
  ASSERT_TRUE(mapped.has_value()) << mapped.error().Format();
  EXPECT_TRUE(mapped->IsOpen());
  EXPECT_FALSE(mapped->Empty());
  ASSERT_EQ(mapped->Size(), content.size());
  EXPECT_EQ(std::string_view(reinterpret_cast<const char*>(mapped->Data()), mapped->Size()),
            content);

  // Move semantics transfer ownership cleanly.
  MappedFile moved = std::move(*mapped);
  EXPECT_FALSE(mapped->IsOpen());
  EXPECT_TRUE(moved.IsOpen());
  EXPECT_EQ(moved.Size(), content.size());

  // 0-byte empty file succeeds cleanly without dereferencing nullptr.
  const auto empty_path = tmp.Path() / "empty.bin";
  {
    std::ofstream out(empty_path, std::ios::binary);
  }
  auto empty_map = MappedFile::OpenReadOnly(empty_path);
  ASSERT_TRUE(empty_map.has_value()) << empty_map.error().Format();
  EXPECT_TRUE(empty_map->IsOpen());
  EXPECT_TRUE(empty_map->Empty());
  EXPECT_EQ(empty_map->Size(), 0u);
  EXPECT_EQ(empty_map->Data(), nullptr);

  // Missing file returns kIo error.
  auto missing = MappedFile::OpenReadOnly(tmp.Path() / "missing.bin");
  ASSERT_FALSE(missing.has_value());
  EXPECT_EQ(missing.error().code, ErrorCode::kIo);

#ifndef _WIN32
  // Named FIFO must fail immediately with O_NONBLOCK instead of hanging.
  const auto fifo_path = tmp.Path() / "nonblocking.fifo";
  ASSERT_EQ(::mkfifo(fifo_path.c_str(), 0600), 0);
  auto fifo_map = MappedFile::OpenReadOnly(fifo_path);
  ASSERT_FALSE(fifo_map.has_value());
  EXPECT_EQ(fifo_map.error().code, ErrorCode::kIo);
#endif
}

TEST(CasStoreTest, ShardedBlobsIdempotencyDepManifestAndCorruptionFuzz) {
  ScopedTempDir tmp("svpp_cas_test");
  CasStore store(tmp.Path());

  // 1. Compressed blob put/get, sharded layout, idempotent overwrite, and corrupt blob miss.
  const std::string blob_str = "serialized-ir-payload-repeated-repeated-repeated";
  const std::span<const uint8_t> blob_span(reinterpret_cast<const uint8_t*>(blob_str.data()),
                                           blob_str.size());
  const Blake3Digest blob_key = Blake3Stream::HashBytes(blob_span);

  const auto miss = store.GetCompressedBlob("blob", blob_key);
  ASSERT_TRUE(miss.has_value());
  EXPECT_FALSE(miss->has_value());

  ASSERT_TRUE(store.PutCompressedBlob("blob", blob_key, blob_span).has_value());
  // Idempotent duplicate write succeeds cleanly.
  ASSERT_TRUE(store.PutCompressedBlob("blob", blob_key, blob_span).has_value());

  const std::filesystem::path expected_path = store.EntryPath("blob", blob_key, "zst");
  EXPECT_TRUE(std::filesystem::is_regular_file(expected_path));
  EXPECT_EQ(expected_path.parent_path().filename().string(), blob_key.ToHex().substr(0, 2));

  const auto hit = store.GetCompressedBlob("blob", blob_key);
  ASSERT_TRUE(hit.has_value());
  ASSERT_TRUE(hit->has_value());
  EXPECT_EQ(std::string_view(reinterpret_cast<const char*>((*hit)->data()), (*hit)->size()),
            blob_str);

  // Corrupt the on-disk .zst file; GetCompressedBlob must return std::nullopt cleanly,
  // and a subsequent PutCompressedBlob must heal the corrupt CAS entry.
  {
    std::ofstream corrupt(expected_path, std::ios::binary | std::ios::trunc);
    const std::string bad = "not-a-zstd-frame";
    corrupt.write(bad.data(), static_cast<std::streamsize>(bad.size()));
  }
  const auto corrupt_res = store.GetCompressedBlob("blob", blob_key);
  ASSERT_TRUE(corrupt_res.has_value());
  EXPECT_FALSE(corrupt_res->has_value());

  ASSERT_TRUE(store.PutCompressedBlob("blob", blob_key, blob_span).has_value());
  const auto healed_blob = store.GetCompressedBlob("blob", blob_key);
  ASSERT_TRUE(healed_blob.has_value());
  ASSERT_TRUE(healed_blob->has_value());
  EXPECT_EQ(std::string_view(reinterpret_cast<const char*>((*healed_blob)->data()),
                             (*healed_blob)->size()),
            blob_str);

  // 2. DepManifest FlatBuffer build -> PutVerifiedFlatBuffer -> GetMappedFlatBuffer -> zero-copy
  // read (with 48-byte BLAKE3 integrity envelope, 16-byte aligned payload).
  const Blake3Digest base_key = Blake3Stream::HashBytes("base-compile-flags-v1");
  const Blake3Digest artifact_key = Blake3Stream::HashBytes("artifact-payload-v1");
  const std::vector<uint8_t> fb_bytes = BuildSampleDepManifestBytes(base_key, artifact_key);

  ASSERT_TRUE(store.PutVerifiedFlatBuffer("flat", base_key, fb_bytes).has_value());
  const auto mapped_fb = store.GetMappedFlatBuffer("flat", base_key);
  ASSERT_TRUE(mapped_fb.has_value());
  ASSERT_TRUE(mapped_fb->has_value());
  EXPECT_EQ((*mapped_fb)->RawSize(), kFlatBufferEnvelopeBytes + fb_bytes.size());
  EXPECT_EQ((*mapped_fb)->PayloadSpan().size(), fb_bytes.size());
  EXPECT_EQ(reinterpret_cast<uintptr_t>((*mapped_fb)->PayloadSpan().data()) % 16u, 0u);

  const DepManifest* root = VerifyFlatBufferRoot<DepManifest>((*mapped_fb)->PayloadSpan());
  ASSERT_NE(root, nullptr);
  EXPECT_EQ(root->schema_tag()->str(), "svpp.dep_manifest/1");
  EXPECT_EQ(root->base_key_hex()->str(), base_key.ToHex());
  EXPECT_EQ(root->artifact_key_hex()->str(), artifact_key.ToHex());
  EXPECT_EQ(root->artifact_kind(), 2u);
  EXPECT_EQ(root->interface_hash_lo(), 0x0123456789ABCDEFULL);
  EXPECT_EQ(root->interface_hash_hi(), 0xFEDCBA9876543210ULL);
  ASSERT_NE(root->dep_files(), nullptr);
  ASSERT_EQ(root->dep_files()->size(), 2u);
  EXPECT_EQ(root->dep_files()->Get(0)->path()->str(), "/proj/rtl/top.sv");
  EXPECT_EQ(root->dep_files()->Get(0)->size_bytes(), 4096u);
  ASSERT_NE(root->lib_dirs(), nullptr);
  ASSERT_EQ(root->lib_dirs()->size(), 1u);
  EXPECT_EQ(root->lib_dirs()->Get(0)->entry_count(), 12u);
  ASSERT_NE(root->defined_units(), nullptr);
  ASSERT_EQ(root->defined_units()->size(), 2u);
  EXPECT_EQ(root->defined_units()->Get(0)->str(), "top");
  ASSERT_NE(root->imported_packages(), nullptr);
  ASSERT_EQ(root->imported_packages()->size(), 1u);
  EXPECT_EQ(root->imported_packages()->Get(0)->str(), "uvm_pkg");

  // 3. PutDepManifest / LoadDepManifest convenience wrappers.
  ASSERT_TRUE(store.PutDepManifest(base_key, fb_bytes).has_value());
  const auto loaded = store.LoadDepManifest(base_key);
  ASSERT_TRUE(loaded.has_value());
  ASSERT_TRUE(loaded->has_value());
  ASSERT_NE((*loaded)->root, nullptr);
  EXPECT_EQ((**loaded)->schema_tag()->str(), "svpp.dep_manifest/1");

  // 4. Corruption sweep over the 48-byte BLAKE3 integrity envelope: EVERY truncation length
  //    (including trailing FlatBuffers alignment padding bytes) fails verification cleanly.
  const std::vector<uint8_t> enveloped = WrapFlatBufferEnvelope(fb_bytes);
  ASSERT_EQ(enveloped.size(), kFlatBufferEnvelopeBytes + fb_bytes.size());
  ASSERT_TRUE(UnwrapVerifiedFlatBufferEnvelope(enveloped).has_value());
  for (size_t cut = 0; cut < enveloped.size(); ++cut) {
    const std::span<const uint8_t> truncated(enveloped.data(), cut);
    EXPECT_FALSE(UnwrapVerifiedFlatBufferEnvelope(truncated).has_value())
        << "truncated enveloped buffer of length " << cut << " unexpectedly verified";
  }

  // 5. Single-byte bit-flip sweep over the 48-byte BLAKE3 integrity envelope: EVERY single
  //    mutated byte (header, payload, and trailing padding) is rejected 100%.
  for (size_t pos = 0; pos < enveloped.size(); ++pos) {
    std::vector<uint8_t> mutated = enveloped;
    mutated[pos] ^= 0xFFu;
    EXPECT_FALSE(UnwrapVerifiedFlatBufferEnvelope(mutated).has_value())
        << "bit-flip at enveloped offset " << pos << " unexpectedly verified";
  }

  // Raw FlatBuffers verifier never crashes on arbitrary truncations or bit-flips, and
  // corrupting root offset bytes [0..3] always rejects on PutDepManifest.
  for (size_t cut = 0; cut < fb_bytes.size(); ++cut) {
    (void)VerifyFlatBufferRoot<DepManifest>(std::span<const uint8_t>(fb_bytes.data(), cut));
  }
  {
    std::vector<uint8_t> mutated = fb_bytes;
    mutated[0] ^= 0xFFu;
    mutated[1] ^= 0xFFu;
    EXPECT_EQ(VerifyFlatBufferRoot<DepManifest>(mutated), nullptr);
    EXPECT_FALSE(store.PutDepManifest(base_key, mutated).has_value());
  }

  // Corrupt on-disk dep manifest (including single trailing-byte truncation and bit-flip)
  // yields clean std::nullopt on LoadDepManifest, and PutDepManifest heals it cleanly.
  const std::filesystem::path dep_path = store.EntryPath("dep", base_key, "fbs");
  {
    std::ofstream bad_dep(dep_path, std::ios::binary | std::ios::trunc);
    bad_dep.write(reinterpret_cast<const char*>(enveloped.data()),
                  static_cast<std::streamsize>(enveloped.size() - 1u));
  }
  const auto trunc_loaded = store.LoadDepManifest(base_key);
  ASSERT_TRUE(trunc_loaded.has_value());
  EXPECT_FALSE(trunc_loaded->has_value());

  {
    std::vector<uint8_t> flipped = enveloped;
    flipped.back() ^= 0x01u;
    std::ofstream bad_dep(dep_path, std::ios::binary | std::ios::trunc);
    bad_dep.write(reinterpret_cast<const char*>(flipped.data()),
                  static_cast<std::streamsize>(flipped.size()));
  }
  const auto flip_loaded = store.LoadDepManifest(base_key);
  ASSERT_TRUE(flip_loaded.has_value());
  EXPECT_FALSE(flip_loaded->has_value());

  // Healing: PutDepManifest replaces corrupt on-disk file atomically.
  ASSERT_TRUE(store.PutDepManifest(base_key, fb_bytes).has_value());
  const auto healed_dep = store.LoadDepManifest(base_key);
  ASSERT_TRUE(healed_dep.has_value());
  ASSERT_TRUE(healed_dep->has_value());
  EXPECT_EQ((**healed_dep)->schema_tag()->str(), "svpp.dep_manifest/1");
  EXPECT_EQ((*healed_dep)->PayloadSpan().size(), fb_bytes.size());
}

TEST(CacheDirResolutionTest, EnvironmentAndExplicitPrecedence) {
  ScopedEnvGuard g_cache_dir("SVPP_CACHE_DIR");
  ScopedEnvGuard g_no_cache("SVPP_NO_CACHE");
  ScopedEnvGuard g_xdg("XDG_CACHE_HOME");

  g_cache_dir.Unset();
  g_no_cache.Unset();
  g_xdg.Set("/tmp/svpp_xdg_root");

  // Default falls back to XDG_CACHE_HOME/svpp on POSIX (or LOCALAPPDATA on Windows).
  const CacheDirResolution res_default = ResolveDefaultCacheDir();
  EXPECT_FALSE(res_default.disabled);
  EXPECT_FALSE(res_default.dir.empty());
#ifndef _WIN32
  EXPECT_EQ(res_default.dir, std::filesystem::path("/tmp/svpp_xdg_root") / "svpp");
#endif

  // SVPP_NO_CACHE=1 disables caching even when SVPP_CACHE_DIR is exported in the shell.
  g_cache_dir.Set("/tmp/svpp_env_override");
  g_no_cache.Set("1");
  const CacheDirResolution res_disabled = ResolveDefaultCacheDir();
  EXPECT_TRUE(res_disabled.disabled);
  EXPECT_TRUE(res_disabled.dir.empty());

  // Clearing SVPP_NO_CACHE restores SVPP_CACHE_DIR precedence.
  g_no_cache.Unset();
  const CacheDirResolution res_env = ResolveDefaultCacheDir();
  EXPECT_FALSE(res_env.disabled);
  EXPECT_EQ(res_env.dir, std::filesystem::path("/tmp/svpp_env_override"));

  // Explicit override takes highest precedence over both SVPP_NO_CACHE and SVPP_CACHE_DIR.
  g_no_cache.Set("1");
  const CacheDirResolution res_explicit =
      ResolveDefaultCacheDir(std::filesystem::path("/tmp/svpp_explicit_override"));
  EXPECT_FALSE(res_explicit.disabled);
  EXPECT_EQ(res_explicit.dir, std::filesystem::path("/tmp/svpp_explicit_override"));
}

std::vector<uint8_t> BuildSamplePrimarySnapshotManifestBytes(const Blake3Digest& primary_key,
                                                             const Blake3Digest& ir_blob_key) {
  flatbuffers::FlatBufferBuilder fbb(1024);

  std::vector<flatbuffers::Offset<PrimaryParamFb>> params;
  params.push_back(CreatePrimaryParamFbDirect(fbb, "WIDTH", "32'd16", /*is_type=*/false));
  params.push_back(CreatePrimaryParamFbDirect(fbb, "DATA_T", "logic [15:0]", /*is_type=*/true));

  const std::vector<int32_t> port_udims = {0, 3};
  std::vector<flatbuffers::Offset<PrimaryPortFb>> ports;
  ports.push_back(CreatePrimaryPortFbDirect(fbb, "clk", /*dir=*/0u, /*width=*/1u,
                                            /*is_signed=*/false, /*four_state=*/true,
                                            /*is_net=*/true, /*net_kind=*/1u,
                                            /*packed_msb=*/0, /*packed_lsb=*/0, nullptr));
  ports.push_back(CreatePrimaryPortFbDirect(fbb, "data_out", /*dir=*/1u, /*width=*/16u,
                                            /*is_signed=*/true, /*four_state=*/true,
                                            /*is_net=*/false, /*net_kind=*/0u,
                                            /*packed_msb=*/15, /*packed_lsb=*/0, &port_udims));

  std::vector<flatbuffers::Offset<HrefRuleFb>> href_rules;
  href_rules.push_back(CreateHrefRuleFbDirect(
      fbb, "u_sub.reg_x", static_cast<uint8_t>(HrefPerm::Read | HrefPerm::Force)));
  href_rules.push_back(CreateHrefRuleFbDirect(
      fbb, "u_sub.*", static_cast<uint8_t>(HrefPerm::Read | HrefPerm::Scope)));

  std::vector<flatbuffers::Offset<PrimaryExportSignalFb>> export_signals;
  export_signals.push_back(CreatePrimaryExportSignalFbDirect(
      fbb, "u_sub.reg_x", /*width=*/8u, /*is_signed=*/false, /*four_state=*/true,
      /*is_net=*/false, /*net_kind=*/0u, /*is_array=*/false, /*array_elem_count=*/0u,
      /*array_low=*/0, /*array_high=*/0));
  export_signals.push_back(CreatePrimaryExportSignalFbDirect(
      fbb, "u_sub.mem", /*width=*/32u, /*is_signed=*/false, /*four_state=*/true,
      /*is_net=*/false, /*net_kind=*/0u, /*is_array=*/true, /*array_elem_count=*/64u,
      /*array_low=*/0, /*array_high=*/63));

  std::vector<flatbuffers::Offset<PrimaryExportScopeFb>> export_scopes;
  export_scopes.push_back(
      CreatePrimaryExportScopeFbDirect(fbb, "u_sub", "sub_mod", /*is_interface=*/false));

  std::vector<flatbuffers::Offset<flatbuffers::String>> source_dep_files;
  source_dep_files.push_back(fbb.CreateString("/proj/rtl/dut_top.sv"));
  source_dep_files.push_back(fbb.CreateString("/proj/rtl/sub_mod.sv"));

  const std::string primary_hex = primary_key.ToHex();
  const std::string blob_hex = ir_blob_key.ToHex();

  const auto root = CreatePrimarySnapshotManifestDirect(
      fbb, "svpp.primary_snapshot/1", "dut_top", primary_hex.c_str(), blob_hex.c_str(),
      /*ir_layout_fingerprint=*/0x1122334455667788ULL, /*ir_schema_version=*/3u,
      /*unit_exp=*/-9, /*precision_exp=*/-12, /*has_non_delay_one_step=*/true, &params, &ports,
      &href_rules, &export_signals, &export_scopes, &source_dep_files);
  FinishPrimarySnapshotManifestBuffer(fbb, root);

  const uint8_t* ptr = fbb.GetBufferPointer();
  return std::vector<uint8_t>(ptr, ptr + fbb.GetSize());
}

TEST(CasStoreTest, PrimarySnapshotManifestRoundTripAndCorruption) {
  ScopedTempDir tmp("svpp_primary_snap_test");
  CasStore store(tmp.Path());

  const std::string raw_ir_str = "svpp-primary-ir-blob-payload-0123456789abcdef-repeated-repeated";
  const std::span<const uint8_t> raw_ir(reinterpret_cast<const uint8_t*>(raw_ir_str.data()),
                                        raw_ir_str.size());
  const Blake3Digest ir_blob_key = Blake3Stream::HashBytes(raw_ir);
  const Blake3Digest primary_key = Blake3Stream::HashBytes("primary-dut-top-key-v1");
  const std::vector<uint8_t> fb_bytes =
      BuildSamplePrimarySnapshotManifestBytes(primary_key, ir_blob_key);

  // Miss before store.
  const auto miss_manifest = store.LoadPrimarySnapshotManifest(primary_key);
  ASSERT_TRUE(miss_manifest.has_value());
  EXPECT_FALSE(miss_manifest->has_value());
  const auto miss_blob = store.LoadPrimarySnapshotIrBlob(ir_blob_key);
  ASSERT_TRUE(miss_blob.has_value());
  EXPECT_FALSE(miss_blob->has_value());

  // Store & round-trip manifest + compressed IR blob.
  ASSERT_TRUE(store.PutPrimarySnapshotManifest(primary_key, fb_bytes).has_value());
  ASSERT_TRUE(store.PutPrimarySnapshotIrBlob(ir_blob_key, raw_ir, /*zstd_level=*/3).has_value());

  const auto loaded = store.LoadPrimarySnapshotManifest(primary_key);
  ASSERT_TRUE(loaded.has_value());
  ASSERT_TRUE(loaded->has_value());
  ASSERT_NE((*loaded)->Root(), nullptr);
  const PrimarySnapshotManifest* root = (*loaded)->Root();
  EXPECT_EQ(root->schema_tag()->str(), "svpp.primary_snapshot/1");
  EXPECT_EQ(root->top_module()->str(), "dut_top");
  EXPECT_EQ(root->primary_key_hex()->str(), primary_key.ToHex());
  EXPECT_EQ(root->ir_blob_key_hex()->str(), ir_blob_key.ToHex());
  EXPECT_EQ(root->ir_layout_fingerprint(), 0x1122334455667788ULL);
  EXPECT_EQ(root->ir_schema_version(), 3u);
  EXPECT_EQ(root->unit_exp(), -9);
  EXPECT_EQ(root->precision_exp(), -12);
  EXPECT_TRUE(root->has_non_delay_one_step());
  ASSERT_NE(root->params(), nullptr);
  ASSERT_EQ(root->params()->size(), 2u);
  EXPECT_EQ(root->params()->Get(0)->name()->str(), "WIDTH");
  EXPECT_EQ(root->params()->Get(0)->value_text()->str(), "32'd16");
  EXPECT_FALSE(root->params()->Get(0)->is_type());
  EXPECT_TRUE(root->params()->Get(1)->is_type());
  ASSERT_NE(root->ports(), nullptr);
  ASSERT_EQ(root->ports()->size(), 2u);
  EXPECT_EQ(root->ports()->Get(1)->name()->str(), "data_out");
  EXPECT_EQ(root->ports()->Get(1)->width(), 16u);
  ASSERT_NE(root->ports()->Get(1)->unpacked_dims(), nullptr);
  ASSERT_EQ(root->ports()->Get(1)->unpacked_dims()->size(), 2u);
  EXPECT_EQ(root->ports()->Get(1)->unpacked_dims()->Get(1), 3);
  ASSERT_NE(root->href_rules(), nullptr);
  ASSERT_EQ(root->href_rules()->size(), 2u);
  EXPECT_EQ(root->href_rules()->Get(0)->path_pattern()->str(), "u_sub.reg_x");
  ASSERT_NE(root->export_signals(), nullptr);
  ASSERT_EQ(root->export_signals()->size(), 2u);
  EXPECT_TRUE(root->export_signals()->Get(1)->is_array());
  EXPECT_EQ(root->export_signals()->Get(1)->array_elem_count(), 64u);
  ASSERT_NE(root->export_scopes(), nullptr);
  ASSERT_EQ(root->export_scopes()->size(), 1u);
  EXPECT_EQ(root->export_scopes()->Get(0)->rel_path()->str(), "u_sub");
  EXPECT_EQ(root->export_scopes()->Get(0)->module_name()->str(), "sub_mod");
  ASSERT_NE(root->source_dep_files(), nullptr);
  ASSERT_EQ(root->source_dep_files()->size(), 2u);

  const auto loaded_ir = store.LoadPrimarySnapshotIrBlob(ir_blob_key);
  ASSERT_TRUE(loaded_ir.has_value());
  ASSERT_TRUE(loaded_ir->has_value());
  EXPECT_EQ(
      std::string_view(reinterpret_cast<const char*>((*loaded_ir)->data()), (*loaded_ir)->size()),
      raw_ir_str);

  // Single-byte corruption of on-disk manifest is rejected cleanly via BLAKE3 envelope.
  const std::filesystem::path snap_path = store.EntryPath("prim_snap", primary_key, "fbs");
  std::vector<uint8_t> on_disk_manifest = WrapFlatBufferEnvelope(fb_bytes);
  on_disk_manifest[kFlatBufferEnvelopeBytes + 4u] ^= 0x01u;
  {
    std::ofstream bad_out(snap_path, std::ios::binary | std::ios::trunc);
    bad_out.write(reinterpret_cast<const char*>(on_disk_manifest.data()),
                  static_cast<std::streamsize>(on_disk_manifest.size()));
  }
  const auto corrupt_manifest = store.LoadPrimarySnapshotManifest(primary_key);
  ASSERT_TRUE(corrupt_manifest.has_value());
  EXPECT_FALSE(corrupt_manifest->has_value());

  // Single-byte corruption of on-disk compressed IR blob is rejected cleanly via Zstd checksum.
  const std::filesystem::path blob_path = store.EntryPath("prim_ir", ir_blob_key, "zst");
  {
    std::ifstream in(blob_path, std::ios::binary);
    std::vector<uint8_t> zst_bytes((std::istreambuf_iterator<char>(in)),
                                   std::istreambuf_iterator<char>());
    ASSERT_FALSE(zst_bytes.empty());
    zst_bytes.back() ^= 0x01u;
    std::ofstream bad_blob(blob_path, std::ios::binary | std::ios::trunc);
    bad_blob.write(reinterpret_cast<const char*>(zst_bytes.data()),
                   static_cast<std::streamsize>(zst_bytes.size()));
  }
  const auto corrupt_blob = store.LoadPrimarySnapshotIrBlob(ir_blob_key);
  ASSERT_TRUE(corrupt_blob.has_value());
  EXPECT_FALSE(corrupt_blob->has_value());

  // Corrupt raw FlatBuffer fails PutPrimarySnapshotManifest validation.
  std::vector<uint8_t> bad_fb = fb_bytes;
  bad_fb[0] ^= 0xFFu;
  bad_fb[1] ^= 0xFFu;
  EXPECT_FALSE(store.PutPrimarySnapshotManifest(primary_key, bad_fb).has_value());
}

std::vector<uint8_t> BuildSampleIrPartitionManifestBytes(const Blake3Digest& part_key,
                                                         const Blake3Digest& ir_blob_key) {
  flatbuffers::FlatBufferBuilder fbb(1024);

  std::vector<flatbuffers::Offset<PartitionParamFb>> params;
  params.push_back(CreatePartitionParamFbDirect(fbb, "W", "32'd16", /*is_type=*/false));
  params.push_back(CreatePartitionParamFbDirect(fbb, "ELEM_T", "logic [7:0]", /*is_type=*/true));

  const std::vector<int32_t> port_udims = {0, 7};
  std::vector<flatbuffers::Offset<PartitionPortFb>> ports;
  ports.push_back(CreatePartitionPortFbDirect(fbb, "clk", /*dir=*/0u, /*width=*/1u,
                                              /*is_signed=*/false, /*four_state=*/true,
                                              /*is_net=*/true, /*net_kind=*/1u,
                                              /*packed_msb=*/0, /*packed_lsb=*/0, nullptr));
  ports.push_back(CreatePartitionPortFbDirect(fbb, "bus_io", /*dir=*/2u, /*width=*/16u,
                                              /*is_signed=*/false, /*four_state=*/true,
                                              /*is_net=*/true, /*net_kind=*/3u,
                                              /*packed_msb=*/15, /*packed_lsb=*/0, &port_udims));

  std::vector<flatbuffers::Offset<PartitionPkgImportFb>> pkg_imports;
  pkg_imports.push_back(CreatePartitionPkgImportFbDirect(
      fbb, "tile_pkg", /*interface_hash_lo=*/0xAAAABBBBCCCCDDDDULL,
      /*interface_hash_hi=*/0x1111222233334444ULL, "pkg-src-hash-01",
      /*used_in_const_eval=*/true));

  std::vector<flatbuffers::Offset<PartitionChildDepFb>> child_deps;
  child_deps.push_back(CreatePartitionChildDepFbDirect(
      fbb, "leaf_alu", "work", "leaf-src-hash-02", /*interface_hash_lo=*/0x5555666677778888ULL,
      /*interface_hash_hi=*/0x99990000AAAABBBBULL, /*is_nested_partition_stub=*/true));

  std::vector<flatbuffers::Offset<PartitionHrefRuleFb>> href_rules;
  href_rules.push_back(CreatePartitionHrefRuleFbDirect(
      fbb, "u_alu.acc", static_cast<uint8_t>(HrefPerm::Read | HrefPerm::Force)));

  const std::vector<int32_t> arr_dims = {0, 3, 0, 7};
  std::vector<flatbuffers::Offset<PartitionExportSignalFb>> export_signals;
  export_signals.push_back(CreatePartitionExportSignalFbDirect(
      fbb, "u_alu.acc", /*width=*/16u, /*is_signed=*/false, /*four_state=*/true,
      /*is_net=*/false, /*net_kind=*/0u, /*is_array=*/false, /*array_elem_count=*/0u,
      /*array_low=*/0, /*array_high=*/0, nullptr));
  export_signals.push_back(CreatePartitionExportSignalFbDirect(
      fbb, "u_alu.rf", /*width=*/32u, /*is_signed=*/false, /*four_state=*/true,
      /*is_net=*/false, /*net_kind=*/0u, /*is_array=*/true, /*array_elem_count=*/32u,
      /*array_low=*/0, /*array_high=*/31, &arr_dims));

  std::vector<flatbuffers::Offset<PartitionExportScopeFb>> export_scopes;
  export_scopes.push_back(
      CreatePartitionExportScopeFbDirect(fbb, "u_alu", "leaf_alu", /*is_interface=*/false));

  const std::string part_hex = part_key.ToHex();
  const std::string blob_hex = ir_blob_key.ToHex();

  const auto root = CreateIrPartitionManifestDirect(
      fbb, "svpp.ir_partition/1", "tile", "work", part_hex.c_str(), blob_hex.c_str(),
      "tile-src-hash-00", /*ir_layout_fingerprint=*/0xCAFEBABE12345678ULL,
      /*ir_schema_version=*/19u, /*unit_exp=*/-9, /*precision_exp=*/-12,
      /*has_non_delay_one_step=*/false, /*has_process_templates=*/true,
      /*eligibility_flags=*/0x3u, &params, &ports, &pkg_imports, &child_deps, &href_rules,
      &export_signals, &export_scopes);
  FinishIrPartitionManifestBuffer(fbb, root);

  const uint8_t* ptr = fbb.GetBufferPointer();
  return std::vector<uint8_t>(ptr, ptr + fbb.GetSize());
}

TEST(CasStoreTest, IrPartitionManifestPersistenceAndCorruption) {
  ScopedTempDir tmp("svpp_ir_part_test");
  CasStore store(tmp.Path());

  const std::string raw_ir_str = "svpp-ir-partition-blob-payload-fedcba9876543210-tile-tile";
  const std::span<const uint8_t> raw_ir(reinterpret_cast<const uint8_t*>(raw_ir_str.data()),
                                        raw_ir_str.size());
  const Blake3Digest ir_blob_key = Blake3Stream::HashBytes(raw_ir);
  const Blake3Digest part_key = Blake3Stream::HashBytes("ir-partition-tile-w16-v1");
  const std::vector<uint8_t> fb_bytes =
      BuildSampleIrPartitionManifestBytes(part_key, ir_blob_key);

  // Cache miss before store.
  const auto miss_manifest = store.LoadIrPartitionManifest(part_key);
  ASSERT_TRUE(miss_manifest.has_value());
  EXPECT_FALSE(miss_manifest->has_value());
  const auto miss_blob = store.LoadIrPartitionIrBlob(ir_blob_key);
  ASSERT_TRUE(miss_blob.has_value());
  EXPECT_FALSE(miss_blob->has_value());

  // Store and reload manifest + compressed IR blob.
  ASSERT_TRUE(store.PutIrPartitionManifest(part_key, fb_bytes).has_value());
  ASSERT_TRUE(store.PutIrPartitionIrBlob(ir_blob_key, raw_ir, /*zstd_level=*/3).has_value());

  const auto loaded = store.LoadIrPartitionManifest(part_key);
  ASSERT_TRUE(loaded.has_value());
  ASSERT_TRUE(loaded->has_value());
  ASSERT_NE((*loaded)->Root(), nullptr);
  const IrPartitionManifest* root = (*loaded)->Root();
  EXPECT_EQ(root->schema_tag()->str(), "svpp.ir_partition/1");
  EXPECT_EQ(root->module_name()->str(), "tile");
  EXPECT_EQ(root->library()->str(), "work");
  EXPECT_EQ(root->partition_key_hex()->str(), part_key.ToHex());
  EXPECT_EQ(root->ir_blob_key_hex()->str(), ir_blob_key.ToHex());
  EXPECT_EQ(root->module_source_hash()->str(), "tile-src-hash-00");
  EXPECT_EQ(root->ir_layout_fingerprint(), 0xCAFEBABE12345678ULL);
  EXPECT_EQ(root->ir_schema_version(), 19u);
  EXPECT_EQ(root->unit_exp(), -9);
  EXPECT_EQ(root->precision_exp(), -12);
  EXPECT_FALSE(root->has_non_delay_one_step());
  EXPECT_TRUE(root->has_process_templates());
  EXPECT_EQ(root->eligibility_flags(), 0x3u);

  ASSERT_NE(root->resolved_params(), nullptr);
  ASSERT_EQ(root->resolved_params()->size(), 2u);
  EXPECT_EQ(root->resolved_params()->Get(0)->name()->str(), "W");
  EXPECT_EQ(root->resolved_params()->Get(0)->value_text()->str(), "32'd16");
  EXPECT_TRUE(root->resolved_params()->Get(1)->is_type());

  ASSERT_NE(root->ports(), nullptr);
  ASSERT_EQ(root->ports()->size(), 2u);
  EXPECT_EQ(root->ports()->Get(1)->name()->str(), "bus_io");
  EXPECT_EQ(root->ports()->Get(1)->width(), 16u);
  ASSERT_NE(root->ports()->Get(1)->unpacked_dims(), nullptr);
  ASSERT_EQ(root->ports()->Get(1)->unpacked_dims()->size(), 2u);
  EXPECT_EQ(root->ports()->Get(1)->unpacked_dims()->Get(1), 7);

  ASSERT_NE(root->pkg_imports(), nullptr);
  ASSERT_EQ(root->pkg_imports()->size(), 1u);
  EXPECT_EQ(root->pkg_imports()->Get(0)->package_name()->str(), "tile_pkg");
  EXPECT_EQ(root->pkg_imports()->Get(0)->interface_hash_lo(), 0xAAAABBBBCCCCDDDDULL);
  EXPECT_EQ(root->pkg_imports()->Get(0)->interface_hash_hi(), 0x1111222233334444ULL);
  EXPECT_EQ(root->pkg_imports()->Get(0)->source_hash()->str(), "pkg-src-hash-01");
  EXPECT_TRUE(root->pkg_imports()->Get(0)->used_in_const_eval());

  ASSERT_NE(root->child_deps(), nullptr);
  ASSERT_EQ(root->child_deps()->size(), 1u);
  EXPECT_EQ(root->child_deps()->Get(0)->unit_name()->str(), "leaf_alu");
  EXPECT_EQ(root->child_deps()->Get(0)->library()->str(), "work");
  EXPECT_EQ(root->child_deps()->Get(0)->source_hash()->str(), "leaf-src-hash-02");
  EXPECT_EQ(root->child_deps()->Get(0)->interface_hash_lo(), 0x5555666677778888ULL);
  EXPECT_EQ(root->child_deps()->Get(0)->interface_hash_hi(), 0x99990000AAAABBBBULL);
  EXPECT_TRUE(root->child_deps()->Get(0)->is_nested_partition_stub());

  ASSERT_NE(root->href_rules(), nullptr);
  ASSERT_EQ(root->href_rules()->size(), 1u);
  EXPECT_EQ(root->href_rules()->Get(0)->path_pattern()->str(), "u_alu.acc");

  ASSERT_NE(root->export_signals(), nullptr);
  ASSERT_EQ(root->export_signals()->size(), 2u);
  ASSERT_NE(root->export_signals()->Get(1)->array_dims(), nullptr);
  ASSERT_EQ(root->export_signals()->Get(1)->array_dims()->size(), 4u);
  EXPECT_EQ(root->export_signals()->Get(1)->array_dims()->Get(3), 7);

  ASSERT_NE(root->export_scopes(), nullptr);
  ASSERT_EQ(root->export_scopes()->size(), 1u);
  EXPECT_EQ(root->export_scopes()->Get(0)->rel_path()->str(), "u_alu");
  EXPECT_EQ(root->export_scopes()->Get(0)->module_name()->str(), "leaf_alu");

  const auto loaded_ir = store.LoadIrPartitionIrBlob(ir_blob_key);
  ASSERT_TRUE(loaded_ir.has_value());
  ASSERT_TRUE(loaded_ir->has_value());
  EXPECT_EQ(
      std::string_view(reinterpret_cast<const char*>((*loaded_ir)->data()), (*loaded_ir)->size()),
      raw_ir_str);

  // Single-byte corruption of on-disk manifest is rejected cleanly via BLAKE3 envelope.
  const std::filesystem::path part_path = store.EntryPath("ir_part", part_key, "fbs");
  std::vector<uint8_t> on_disk_manifest = WrapFlatBufferEnvelope(fb_bytes);
  on_disk_manifest[kFlatBufferEnvelopeBytes + 4u] ^= 0x01u;
  {
    std::ofstream bad_out(part_path, std::ios::binary | std::ios::trunc);
    bad_out.write(reinterpret_cast<const char*>(on_disk_manifest.data()),
                  static_cast<std::streamsize>(on_disk_manifest.size()));
  }
  const auto corrupt_manifest = store.LoadIrPartitionManifest(part_key);
  ASSERT_TRUE(corrupt_manifest.has_value());
  EXPECT_FALSE(corrupt_manifest->has_value());

  // Single-byte corruption of on-disk compressed IR blob is rejected cleanly via Zstd checksum.
  const std::filesystem::path blob_path = store.EntryPath("ir_part_blob", ir_blob_key, "zst");
  {
    std::ifstream in(blob_path, std::ios::binary);
    std::vector<uint8_t> zst_bytes((std::istreambuf_iterator<char>(in)),
                                   std::istreambuf_iterator<char>());
    ASSERT_FALSE(zst_bytes.empty());
    zst_bytes.back() ^= 0x01u;
    std::ofstream bad_blob(blob_path, std::ios::binary | std::ios::trunc);
    bad_blob.write(reinterpret_cast<const char*>(zst_bytes.data()),
                   static_cast<std::streamsize>(zst_bytes.size()));
  }
  const auto corrupt_blob = store.LoadIrPartitionIrBlob(ir_blob_key);
  ASSERT_TRUE(corrupt_blob.has_value());
  EXPECT_FALSE(corrupt_blob->has_value());

  // Corrupt raw FlatBuffer fails PutIrPartitionManifest validation.
  std::vector<uint8_t> bad_fb = fb_bytes;
  bad_fb[0] ^= 0xFFu;
  bad_fb[1] ^= 0xFFu;
  EXPECT_FALSE(store.PutIrPartitionManifest(part_key, bad_fb).has_value());
}

}  // namespace
}  // namespace svpp::cache
