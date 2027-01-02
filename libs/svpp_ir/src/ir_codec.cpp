// =============================================================================
// svpp_ir/src/ir_codec.cpp — Pure-IR SimDesign FlatBuffers Pack Codec Facade
// =============================================================================

/// @file ir_codec.cpp
/// @brief Pure-IR `SimDesign` FlatBuffers SoA pack serialization, enveloped
///        buffer codec, and atomic disk persistence facade.

#include <fmt/format.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <limits>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#include "ir_pack_internal.hpp"
#include "svpp/base/fs_util.hpp"
#include "svpp/ir/codec.hpp"
#include "svpp/ir/mapped_view.hpp"

#ifdef _WIN32
#include <process.h>
#else
#include <unistd.h>
#endif

namespace svpp::ir {

namespace {

[[nodiscard]] uint64_t CurrentPid() noexcept {
#ifdef _WIN32
  return static_cast<uint64_t>(::_getpid());
#else
  return static_cast<uint64_t>(::getpid());
#endif
}

[[nodiscard]] Status WriteAtomicFile(const std::filesystem::path& path,
                                     std::span<const uint8_t> bytes) {
  SVPP_RETURN_IF_ERROR(base::EnsureParentDir(path));
  static std::atomic<uint64_t> seq_counter{0u};
  const uint64_t seq = seq_counter.fetch_add(1u, std::memory_order_relaxed);
  const std::filesystem::path tmp(fmt::format("{}.tmp.{}.{}", path.string(), CurrentPid(), seq));
  {
    std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
    if (!out.is_open()) {
      return std::unexpected(Error::Make(
          ErrorCode::kIo, fmt::format("failed to open temp IR pack file '{}'", tmp.string())));
    }
    const auto max_chunk = static_cast<size_t>(std::numeric_limits<std::streamsize>::max());
    size_t offset = 0u;
    while (offset < bytes.size()) {
      const size_t n = std::min(bytes.size() - offset, max_chunk);
      out.write(reinterpret_cast<const char*>(bytes.data() + offset),
                static_cast<std::streamsize>(n));
      if (!out.good()) {
        break;
      }
      offset += n;
    }
    out.flush();
    if (!out.good()) {
      out.close();
      std::error_code rm_ec;
      (void)std::filesystem::remove(tmp, rm_ec);
      return std::unexpected(Error::Make(
          ErrorCode::kIo, fmt::format("failed writing temp IR pack file '{}'", tmp.string())));
    }
  }
  std::error_code ec;
  std::filesystem::rename(tmp, path, ec);
  if (ec) {
    std::error_code rm_ec;
    (void)std::filesystem::remove(tmp, rm_ec);
    return std::unexpected(
        Error::Make(ErrorCode::kIo, fmt::format("failed renaming IR pack '{}' -> '{}': {}",
                                                tmp.string(), path.string(), ec.message())));
  }
  return OkStatus();
}

}  // namespace

Result<std::vector<uint8_t>> SerializeDesignPayload(const SimDesign& design) {
  return ir_cache_detail::BuildIrPackFlatBuffer(design, {});
}

Result<SimDesign> DeserializeDesignPayload(std::span<const uint8_t> payload) {
  SVPP_ASSIGN_OR_RETURN(const auto view, MappedSimDesignView::FromRawPayload(payload));
  return view.Hydrate();
}

Result<std::vector<uint8_t>> SerializeSimDesignToBuffer(const SimDesign& design) {
  SVPP_ASSIGN_OR_RETURN(const auto payload, ir_cache_detail::BuildIrPackFlatBuffer(design, {}));
  return ir_cache_detail::WrapIrPackEnvelope(payload);
}

Result<SimDesign> DeserializeSimDesignFromBuffer(std::span<const uint8_t> bytes) {
  SVPP_ASSIGN_OR_RETURN(const auto view, MappedSimDesignView::FromBuffer(bytes));
  return view.Hydrate();
}

Status SaveSimDesignPack(const SimDesign& design, const std::filesystem::path& path,
                         std::string_view source_fingerprint, std::string* out_blake3_hex,
                         uint64_t* out_payload_bytes) {
  SVPP_ASSIGN_OR_RETURN(const auto payload,
                        ir_cache_detail::BuildIrPackFlatBuffer(design, source_fingerprint));
  cache::Blake3Digest digest{};
  const auto framed = ir_cache_detail::WrapIrPackEnvelope(payload, &digest);
  SVPP_RETURN_IF_ERROR(WriteAtomicFile(path, framed));
  if (out_blake3_hex != nullptr) {
    *out_blake3_hex = digest.ToHex();
  }
  if (out_payload_bytes != nullptr) {
    *out_payload_bytes = static_cast<uint64_t>(payload.size());
  }
  return OkStatus();
}

}  // namespace svpp::ir
