#include "svpp/base/arena.hpp"

#include <algorithm>
#include <cstring>

#include "svpp/base/error.hpp"

namespace svpp {

namespace {

[[nodiscard]] constexpr size_t AlignUp(size_t value, size_t alignment) noexcept {
  return (value + (alignment - 1u)) & ~(alignment - 1u);
}

}  // namespace

Arena::Arena(size_t chunk_bytes) noexcept
    : default_chunk_bytes_(std::max<size_t>(chunk_bytes, 4096u)) {}

void Arena::AddChunk(size_t min_bytes) {
  const size_t cap = std::max(default_chunk_bytes_, min_bytes);
  Chunk chunk;
  chunk.data.resize(cap);
  chunk.capacity = cap;
  chunk.offset = 0;
  chunks_.push_back(std::move(chunk));
  active_chunk_ = chunks_.size() - 1;
  bytes_allocated_ += cap;
}

void* Arena::AllocBytes(size_t bytes, size_t alignment) {
  const size_t eff_align = alignment == 0 ? 1u : alignment;
  SVPP_CHECK((eff_align & (eff_align - 1u)) == 0, "Arena alignment must be a power of two");
  const size_t eff_bytes = bytes == 0 ? 1u : bytes;

  if (chunks_.empty()) {
    AddChunk(eff_bytes + eff_align);
  }

  for (;;) {
    Chunk& chunk = chunks_[active_chunk_];
    const auto base_addr = reinterpret_cast<uintptr_t>(chunk.data.data());
    const size_t aligned_addr = AlignUp(base_addr + chunk.offset, eff_align);
    const size_t new_offset = (aligned_addr - base_addr) + eff_bytes;
    if (new_offset <= chunk.capacity) {
      void* result = chunk.data.data() + (aligned_addr - base_addr);
      chunk.offset = new_offset;
      bytes_used_ += eff_bytes;
      return result;
    }
    if (active_chunk_ + 1 < chunks_.size()) {
      ++active_chunk_;
      chunks_[active_chunk_].offset = 0;
    } else {
      AddChunk(eff_bytes + eff_align);
    }
  }
}

std::string_view Arena::AllocString(std::string_view text) {
  auto* dst = static_cast<char*>(AllocBytes(text.size() + 1, alignof(char)));
  if (!text.empty()) {
    std::memcpy(dst, text.data(), text.size());
  }
  dst[text.size()] = '\0';
  return {dst, text.size()};
}

void Arena::Reset() noexcept {
  for (Chunk& chunk : chunks_) {
    chunk.offset = 0;
  }
  active_chunk_ = 0;
  bytes_used_ = 0;
}

}  // namespace svpp
