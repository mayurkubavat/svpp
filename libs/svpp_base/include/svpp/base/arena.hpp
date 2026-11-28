// =============================================================================
// svpp/base/arena.hpp — Contiguous Bump-Pointer Arena for Compiler AST & IR
// =============================================================================
//
// HOW THIS MODULE WORKS
// ---------------------
// Compilers allocate millions of short-lived tokens, CST/AST nodes, and symbols
// whose lifetimes end together when a compilation unit finishes. Calling the
// system `malloc`/`free` per node fragments memory and destroys cache locality.
//
// `svpp::Arena` allocates fixed-minimum 4 MiB slabs (or larger slabs for
// oversized allocations) and hands out aligned slices in O(1) via a single
// pointer bump. Only trivially destructible types are allowed via `Alloc<T>`
// (enforced by a C++20 `requires` constraint), guaranteeing O(1) teardown when
// the `Arena` is destroyed or `Reset()`.
//
// Thread-safety: NOT thread-safe. Each parser worker owns its own `Arena`.
// =============================================================================

#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

namespace svpp {

/// Monotonic bump-pointer allocator for trivially destructible AST/IR nodes.
class Arena {
 public:
  static constexpr size_t kDefaultChunkBytes = size_t{4} * 1024u * 1024u;  // 4 MiB slabs.

  explicit Arena(size_t chunk_bytes = kDefaultChunkBytes) noexcept;
  ~Arena() = default;

  Arena(const Arena&) = delete;
  Arena& operator=(const Arena&) = delete;
  Arena(Arena&&) noexcept = default;
  Arena& operator=(Arena&&) noexcept = default;

  /// Allocates `bytes` aligned to `alignment` (must be a power of two).
  [[nodiscard]] void* AllocBytes(size_t bytes, size_t alignment);

  /// Constructs a trivially destructible `T` directly inside the arena.
  template <typename T, typename... Args>
    requires std::is_trivially_destructible_v<T>
  [[nodiscard]] T* Alloc(Args&&... args) {
    void* mem = AllocBytes(sizeof(T), alignof(T));
    return ::new (mem) T(std::forward<Args>(args)...);
  }

  /// Copies a contiguous span of trivially destructible `T` elements into the arena.
  template <typename T>
    requires std::is_trivially_destructible_v<T> && std::is_trivially_copyable_v<T>
  [[nodiscard]] std::span<T> AllocSpan(std::span<const T> items) {
    if (items.empty()) {
      return {};
    }
    void* mem = AllocBytes(sizeof(T) * items.size(), alignof(T));
    auto* dst = static_cast<T*>(mem);
    for (size_t i = 0; i < items.size(); ++i) {
      dst[i] = items[i];
    }
    return {dst, items.size()};
  }

  /// Interns a UTF-8 string into the arena with a trailing NUL byte and returns a view.
  [[nodiscard]] std::string_view AllocString(std::string_view text);

  /// Resets all chunk cursors to zero, reusing existing memory slabs in O(chunks).
  void Reset() noexcept;

  /// Total payload bytes handed out since construction or last `Reset()`.
  [[nodiscard]] size_t BytesUsed() const noexcept { return bytes_used_; }

  /// Total capacity reserved across all backing slabs.
  [[nodiscard]] size_t BytesAllocated() const noexcept { return bytes_allocated_; }

  /// Number of backing slabs currently owned.
  [[nodiscard]] size_t ChunkCount() const noexcept { return chunks_.size(); }

 private:
  struct Chunk {
    std::vector<std::byte> data;
    size_t capacity = 0;
    size_t offset = 0;
  };

  void AddChunk(size_t min_bytes);

  size_t default_chunk_bytes_;
  std::vector<Chunk> chunks_;
  size_t active_chunk_ = 0;
  size_t bytes_used_ = 0;
  size_t bytes_allocated_ = 0;
};

}  // namespace svpp
