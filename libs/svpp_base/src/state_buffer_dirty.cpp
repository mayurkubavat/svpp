/// @file state_buffer_dirty.cpp
/// @brief Incremental dirty-signal and dirty-array tracking and plane synchronization
///        for `svpp::StateBuffer`.

#include <fmt/format.h>

#include <algorithm>
#include <cstring>
#include <limits>

#include "svpp/base/state_buffer.hpp"

namespace svpp {

uint64_t StateBuffer::HashArrayLayoutEntry(size_t idx, const ArrayLayout& lay,
                                           const Logic4& init_val) noexcept {
  uint64_t h = 14695981039346656037ULL;
  auto mix = [&](uint64_t v) noexcept {
    h ^= v;
    h *= 1099511628211ULL;
  };
  mix(static_cast<uint64_t>(idx));
  mix(lay.word_offset);
  mix(static_cast<uint64_t>(lay.elem_word_count));
  mix(static_cast<uint64_t>(lay.elem_width));
  mix(static_cast<uint64_t>(lay.elem_count));
  mix((lay.is_signed ? 1ULL : 0ULL) | (lay.four_state ? 2ULL : 0ULL) |
      (lay.storage_allocated ? 4ULL : 0ULL));
  mix(static_cast<uint64_t>(init_val.Width()));
  mix(init_val.IsSigned() ? 1ULL : 0ULL);
  for (uint32_t w : init_val.ValWords()) {
    mix(static_cast<uint64_t>(w));
  }
  for (uint32_t w : init_val.XzWords()) {
    mix(static_cast<uint64_t>(w));
  }
  return h;
}

Status StateBuffer::EnsureArrayAllocated(size_t array_idx) {
  ArrayLayout& lay = arrays_[array_idx];
  if (lay.storage_allocated) {
    return OkStatus();
  }
  const uint64_t max_words =
      std::min<uint64_t>(kMaxPlanarWords, std::numeric_limits<size_t>::max() / sizeof(uint32_t));
  const uint64_t cur_words = static_cast<uint64_t>(array_val_words_.size());
  const uint64_t total_words_u64 =
      static_cast<uint64_t>(lay.elem_word_count) * static_cast<uint64_t>(lay.elem_count);
  if (cur_words > max_words || total_words_u64 > max_words - cur_words) {
    return std::unexpected(
        Error::Make(ErrorCode::kResourceLimit, "StateBuffer lazy array allocation overflow"));
  }
  const auto total_words = static_cast<size_t>(total_words_u64);
  const size_t old_size = array_val_words_.size();
  const size_t new_size = old_size + total_words;
  if (new_size > array_val_words_.capacity() || new_size > array_xz_words_.capacity()) {
    const size_t cap = std::max(array_val_words_.capacity(), array_xz_words_.capacity());
    const size_t max_cap = std::min(array_val_words_.max_size(), array_xz_words_.max_size()) / 2u;
    const size_t grown = (cap > max_cap) ? new_size : std::max(new_size, cap * 2u);
    array_val_words_.reserve(grown);
    array_xz_words_.reserve(grown);
  }
  array_val_words_.resize(new_size);
  array_xz_words_.resize(new_size);
  if (total_words > 0u) {
    uint32_t* const val_dst = array_val_words_.data() + old_size;
    uint32_t* const xz_dst = array_xz_words_.data() + old_size;
    const auto init_val = array_init_vals_[array_idx].ValWords();
    const auto init_xz = array_init_vals_[array_idx].XzWords();
    if (lay.elem_word_count == 1u) {
      std::fill_n(val_dst, lay.elem_count, init_val[0]);
      std::fill_n(xz_dst, lay.elem_count, init_xz[0]);
    } else {
      const size_t ewc = lay.elem_word_count;
      const size_t ewc_bytes = ewc * sizeof(uint32_t);
      std::memcpy(val_dst, init_val.data(), ewc_bytes);
      std::memcpy(xz_dst, init_xz.data(), ewc_bytes);
      for (size_t filled = ewc; filled < total_words;) {
        const size_t chunk = std::min(filled, total_words - filled);
        const size_t chunk_bytes = chunk * sizeof(uint32_t);
        std::memcpy(val_dst + filled, val_dst, chunk_bytes);
        std::memcpy(xz_dst + filled, xz_dst, chunk_bytes);
        filled += chunk;
      }
    }
  }
  array_layout_sig_ ^= HashArrayLayoutEntry(array_idx, lay, array_init_vals_[array_idx]);
  lay.word_offset = static_cast<uint64_t>(old_size);
  lay.storage_allocated = true;
  array_layout_sig_ ^= HashArrayLayoutEntry(array_idx, lay, array_init_vals_[array_idx]);
  return OkStatus();
}

bool DesignLayoutCertificate::Covers(const StateBuffer& buf) const noexcept {
  return valid && buf.SignalCount() == signal_count && buf.ArrayCount() == array_count &&
         buf.ValWords().size() == total_signal_words &&
         buf.XzWords().size() == total_signal_words &&
         (buf.ForceMaskWords().empty() || buf.ForceMaskWords().size() == total_signal_words) &&
         buf.ArrayValWords().size() == buf.ArrayXzWords().size() &&
         buf.LogicalArrayWordCount() == total_array_words &&
         buf.ArrayValWords().size() <= total_array_words;
}

Result<DesignLayoutCertificate> StateBuffer::BuildLayoutCertificate() const {
  const bool force_empty =
      force_mask_.empty() && force_val_.empty() && force_xz_.empty() && active_force_words_ == 0u;
  const bool force_full =
      (force_mask_.size() == val_words_.size() && force_val_.size() == val_words_.size() &&
       force_xz_.size() == val_words_.size());
  if (val_words_.size() != xz_words_.size() || (!force_empty && !force_full)) {
    return std::unexpected(
        Error::Make(ErrorCode::kInternal, "StateBuffer planar signal vectors differ in length"));
  }
  if (array_val_words_.size() != array_xz_words_.size() ||
      arrays_.size() != array_init_vals_.size()) {
    return std::unexpected(
        Error::Make(ErrorCode::kInternal, "StateBuffer planar array vectors differ in length"));
  }
  if (val_words_.size() > kMaxPlanarWords || array_val_words_.size() > kMaxPlanarWords ||
      logical_array_words_ > kMaxPlanarWords ||
      signals_.size() >= std::numeric_limits<uint32_t>::max() ||
      arrays_.size() >= std::numeric_limits<uint32_t>::max()) {
    return std::unexpected(
        Error::Make(ErrorCode::kInternal, "StateBuffer exceeds planar layout ceiling"));
  }

  const auto total_sig_words = static_cast<uint64_t>(val_words_.size());
  uint64_t prev_sig_end = 0u;
  for (size_t i = 0; i < signals_.size(); ++i) {
    const SignalLayout& lay = signals_[i];
    // Overflow-safe check matching `KernelSafety.layoutCertValid`, plus `word_count ==
    // WordCount(width)` so narrow (`<=32b` / `<=64b`) fast-path word counts are certificate-backed.
    if (lay.width == 0u || lay.word_count == 0u ||
        static_cast<size_t>(lay.word_count) != WordCount(lay.width) ||
        lay.word_offset > total_sig_words || lay.word_count > total_sig_words - lay.word_offset ||
        lay.word_offset < prev_sig_end) {
      return std::unexpected(
          Error::Make(ErrorCode::kInternal,
                      fmt::format("StateBuffer layout certificate violation on SignalId({})", i)));
    }
    prev_sig_end = lay.word_offset + static_cast<uint64_t>(lay.word_count);
  }

  const auto total_arr_words = static_cast<uint64_t>(array_val_words_.size());
  uint64_t sum_logical_arr_words = 0u;
  uint64_t prev_arr_end = 0u;
  bool arr_ordered = true;
  for (size_t i = 0; i < arrays_.size(); ++i) {
    const ArrayLayout& lay = arrays_[i];
    if (lay.elem_word_count == 0u) {
      return std::unexpected(
          Error::Make(ErrorCode::kInternal,
                      fmt::format("StateBuffer layout certificate violation on ArrayId({})", i)));
    }
    const uint64_t span_words =
        static_cast<uint64_t>(lay.elem_word_count) * static_cast<uint64_t>(lay.elem_count);
    if (span_words > kMaxPlanarWords - sum_logical_arr_words) {
      return std::unexpected(
          Error::Make(ErrorCode::kInternal,
                      fmt::format("StateBuffer layout certificate overflow on ArrayId({})", i)));
    }
    sum_logical_arr_words += span_words;
    if (!lay.storage_allocated) {
      if (lay.word_offset != ArrayLayout::kUnallocatedOffset) {
        return std::unexpected(Error::Make(
            ErrorCode::kInternal,
            fmt::format("StateBuffer layout certificate violation on lazy ArrayId({})", i)));
      }
      continue;
    }
    if (lay.word_offset > total_arr_words || span_words > total_arr_words - lay.word_offset) {
      return std::unexpected(
          Error::Make(ErrorCode::kInternal,
                      fmt::format("StateBuffer layout certificate violation on ArrayId({})", i)));
    }
    if (lay.word_offset < prev_arr_end) {
      arr_ordered = false;
    }
    prev_arr_end = std::max(prev_arr_end, lay.word_offset + span_words);
  }
  if (!arr_ordered) {
    std::vector<std::pair<uint64_t, uint64_t>> spans;
    spans.reserve(arrays_.size());
    for (const ArrayLayout& lay : arrays_) {
      if (!lay.storage_allocated) {
        continue;
      }
      const uint64_t span_words =
          static_cast<uint64_t>(lay.elem_word_count) * static_cast<uint64_t>(lay.elem_count);
      spans.emplace_back(lay.word_offset, lay.word_offset + span_words);
    }
    std::sort(spans.begin(), spans.end());
    for (size_t i = 1u; i < spans.size(); ++i) {
      if (spans[i].first < spans[i - 1u].second) {
        return std::unexpected(
            Error::Make(ErrorCode::kInternal,
                        "StateBuffer layout certificate overlap across allocated arrays"));
      }
    }
  }

  return DesignLayoutCertificate{
      .signal_count = static_cast<uint32_t>(signals_.size()),
      .array_count = static_cast<uint32_t>(arrays_.size()),
      .total_signal_words = total_sig_words,
      .total_array_words = sum_logical_arr_words,
      .valid = true,
  };
}

void StateBuffer::EnableDirtyTracking(bool enable) {
  dirty_tracking_enabled_ = enable;
  dirty_sigs_overflow_ = false;
  dirty_arrays_overflow_ = false;
  dirty_sigs_.clear();
  dirty_array_elems_.clear();
  if (enable) {
    dirty_sig_bits_.assign((signals_.size() + 63u) / 64u, 0ULL);
  } else {
    dirty_sig_bits_.clear();
  }
}

void StateBuffer::ResetDirtyTracking() const noexcept {
  if (dirty_sigs_overflow_) {
    std::fill(dirty_sig_bits_.begin(), dirty_sig_bits_.end(), 0ULL);
  } else {
    for (uint32_t sig_idx : dirty_sigs_) {
      const size_t w = static_cast<size_t>(sig_idx) >> 6u;
      if (w < dirty_sig_bits_.size()) {
        dirty_sig_bits_[w] = 0ULL;
      }
    }
  }
  dirty_sigs_.clear();
  dirty_array_elems_.clear();
  dirty_sigs_overflow_ = false;
  dirty_arrays_overflow_ = false;
}

void StateBuffer::MarkSignalDirty(SignalId id) noexcept {
  if (!dirty_tracking_enabled_ || dirty_sigs_overflow_ || !id.IsValid()) {
    return;
  }
  const uint32_t idx = id.raw;
  if (idx >= signals_.size()) {
    return;
  }
  const size_t w = static_cast<size_t>(idx) >> 6u;
  if (w >= dirty_sig_bits_.size()) {
    dirty_sigs_overflow_ = true;
    return;
  }
  const uint64_t bit = uint64_t{1} << (idx & 63u);
  if ((dirty_sig_bits_[w] & bit) != 0ULL) {
    return;
  }
  dirty_sig_bits_[w] |= bit;
  dirty_sigs_.push_back(idx);
  if (signals_.size() >= 64u && dirty_sigs_.size() > (signals_.size() / 4u)) {
    dirty_sigs_overflow_ = true;
  }
}

void StateBuffer::MarkArrayElemDirty(ArrayId id, uint32_t flat_index) noexcept {
  if (!dirty_tracking_enabled_ || dirty_arrays_overflow_ || !id.IsValid()) {
    return;
  }
  const uint32_t aidx = id.raw;
  if (aidx >= arrays_.size() || flat_index >= arrays_[aidx].elem_count) {
    return;
  }
  const size_t cap = std::max<size_t>(64u, array_val_words_.size() / 4u);
  if (dirty_array_elems_.size() >= cap) {
    dirty_arrays_overflow_ = true;
    return;
  }
  dirty_array_elems_.emplace_back(aidx, flat_index);
}

size_t StateBuffer::SyncSignalPlanesFrom(const StateBuffer& src) {
  if (this == &src) {
    return 0u;
  }
  const bool layouts_match =
      (signals_.size() == src.signals_.size() && val_words_.size() == src.val_words_.size());
  if (!layouts_match || !src.dirty_tracking_enabled_ || src.dirty_sigs_overflow_) {
    CopySignalPlanesFrom(src);
    if (src.dirty_tracking_enabled_) {
      if (src.dirty_sigs_overflow_) {
        std::fill(src.dirty_sig_bits_.begin(), src.dirty_sig_bits_.end(), 0ULL);
      } else {
        for (uint32_t sig_idx : src.dirty_sigs_) {
          const size_t w = static_cast<size_t>(sig_idx) >> 6u;
          if (w < src.dirty_sig_bits_.size()) {
            src.dirty_sig_bits_[w] = 0ULL;
          }
        }
      }
      src.dirty_sigs_.clear();
      src.dirty_sigs_overflow_ = false;
    }
    return signals_.size();
  }

  const size_t synced = src.dirty_sigs_.size();
  const bool sync_force = (active_force_words_ != 0u || src.active_force_words_ != 0u);
  if (sync_force && src.active_force_words_ != 0u) {
    EnsureForcePlanesAllocated();
  }
  const bool src_has_force_planes = !src.force_mask_.empty();
  const bool dst_has_force_planes = !force_mask_.empty();
  for (uint32_t sig_idx : src.dirty_sigs_) {
    const SignalLayout& lay = src.signals_[sig_idx];
    const size_t off = static_cast<size_t>(lay.word_offset);
    const uint32_t wc = lay.word_count;
    if (wc == 1u) {
      val_words_[off] = src.val_words_[off];
      xz_words_[off] = src.xz_words_[off];
      if (sync_force && dst_has_force_planes) {
        if (src_has_force_planes) {
          force_mask_[off] = src.force_mask_[off];
          force_val_[off] = src.force_val_[off];
          force_xz_[off] = src.force_xz_[off];
        } else {
          force_mask_[off] = 0u;
          force_val_[off] = 0u;
          force_xz_[off] = 0u;
        }
      }
    } else {
      const size_t bytes = static_cast<size_t>(wc) * sizeof(uint32_t);
      std::memcpy(val_words_.data() + off, src.val_words_.data() + off, bytes);
      std::memcpy(xz_words_.data() + off, src.xz_words_.data() + off, bytes);
      if (sync_force && dst_has_force_planes) {
        if (src_has_force_planes) {
          std::memcpy(force_mask_.data() + off, src.force_mask_.data() + off, bytes);
          std::memcpy(force_val_.data() + off, src.force_val_.data() + off, bytes);
          std::memcpy(force_xz_.data() + off, src.force_xz_.data() + off, bytes);
        } else {
          std::memset(force_mask_.data() + off, 0, bytes);
          std::memset(force_val_.data() + off, 0, bytes);
          std::memset(force_xz_.data() + off, 0, bytes);
        }
      }
    }
    const size_t w = static_cast<size_t>(sig_idx) >> 6u;
    if (w < src.dirty_sig_bits_.size()) {
      src.dirty_sig_bits_[w] = 0ULL;
    }
  }
  // If destination had active forces outside src's dirty list and src is now completely unforced,
  // clear destination force planes cleanly regardless of whether src allocated force planes.
  if (src.active_force_words_ == 0u && active_force_words_ != 0u && dst_has_force_planes) {
    std::fill(force_mask_.begin(), force_mask_.end(), 0u);
    std::fill(force_val_.begin(), force_val_.end(), 0u);
    std::fill(force_xz_.begin(), force_xz_.end(), 0u);
  }
  if (sync_force) InvalidateForceBitmap();
  active_force_words_ = src.active_force_words_;
  src.dirty_sigs_.clear();
  src.dirty_sigs_overflow_ = false;
  if (dirty_tracking_enabled_ && synced > 0u) {
    dirty_sigs_overflow_ = true;
  }
  return synced;
}

size_t StateBuffer::SyncAllPlanesFrom(const StateBuffer& src, bool include_arrays) {
  if (this == &src) {
    return 0u;
  }
  if (!include_arrays) {
    const size_t synced = SyncSignalPlanesFrom(src);
    if (src.dirty_tracking_enabled_) {
      src.dirty_array_elems_.clear();
      src.dirty_arrays_overflow_ = false;
    }
    return synced;
  }

  const size_t synced_sigs = SyncSignalPlanesFrom(src);
  const bool arr_match = (arrays_.size() == src.arrays_.size() &&
                          array_val_words_.size() == src.array_val_words_.size() &&
                          array_layout_sig_ == src.array_layout_sig_);
  if (!arr_match || !src.dirty_tracking_enabled_ || src.dirty_arrays_overflow_) {
    const bool exact_arr_match =
        arr_match && arrays_ == src.arrays_ && array_init_vals_ == src.array_init_vals_;
    if (!exact_arr_match) {
      arrays_ = src.arrays_;
      array_init_vals_ = src.array_init_vals_;
      logical_array_words_ = src.logical_array_words_;
      array_layout_sig_ = src.array_layout_sig_;
      array_val_words_ = src.array_val_words_;
      array_xz_words_ = src.array_xz_words_;
    } else if (!src.array_val_words_.empty()) {
      const size_t bytes = src.array_val_words_.size() * sizeof(uint32_t);
      std::memcpy(array_val_words_.data(), src.array_val_words_.data(), bytes);
      std::memcpy(array_xz_words_.data(), src.array_xz_words_.data(), bytes);
    }
    if (!array_forces_.empty() || !src.array_forces_.empty()) {
      array_forces_ = src.array_forces_;
    }
    src.dirty_array_elems_.clear();
    src.dirty_arrays_overflow_ = false;
    if (dirty_tracking_enabled_) {
      dirty_arrays_overflow_ = true;
    }
    return synced_sigs;
  }

  for (const auto& [aidx, elem_idx] : src.dirty_array_elems_) {
    const ArrayLayout& lay = src.arrays_[aidx];
    if (!lay.storage_allocated || !arrays_[aidx].storage_allocated ||
        arrays_[aidx].word_offset != lay.word_offset) {
      arrays_ = src.arrays_;
      array_init_vals_ = src.array_init_vals_;
      logical_array_words_ = src.logical_array_words_;
      array_layout_sig_ = src.array_layout_sig_;
      array_val_words_ = src.array_val_words_;
      array_xz_words_ = src.array_xz_words_;
      break;
    }
    const size_t base = static_cast<size_t>(lay.word_offset) +
                        static_cast<size_t>(elem_idx) * static_cast<size_t>(lay.elem_word_count);
    if (lay.elem_word_count == 1u) {
      array_val_words_[base] = src.array_val_words_[base];
      array_xz_words_[base] = src.array_xz_words_[base];
    } else {
      const size_t bytes = static_cast<size_t>(lay.elem_word_count) * sizeof(uint32_t);
      std::memcpy(array_val_words_.data() + base, src.array_val_words_.data() + base, bytes);
      std::memcpy(array_xz_words_.data() + base, src.array_xz_words_.data() + base, bytes);
    }
  }
  if (!array_forces_.empty() || !src.array_forces_.empty()) {
    array_forces_ = src.array_forces_;
  }
  const bool any_arr = !src.dirty_array_elems_.empty();
  src.dirty_array_elems_.clear();
  src.dirty_arrays_overflow_ = false;
  if (dirty_tracking_enabled_ && any_arr) {
    dirty_arrays_overflow_ = true;
  }
  return synced_sigs;
}

void StateBuffer::CopySignalPlanesFrom(const StateBuffer& src) {
  if (this == &src) return;
  if (signals_.size() != src.signals_.size() || val_words_.size() != src.val_words_.size()) {
    signals_ = src.signals_;
    val_words_ = src.val_words_;
    xz_words_ = src.xz_words_;
    if (src.active_force_words_ == 0u) {
      force_mask_.clear();
      force_val_.clear();
      force_xz_.clear();
    } else {
      force_mask_ = src.force_mask_;
      force_val_ = src.force_val_;
      force_xz_ = src.force_xz_;
    }
    InvalidateForceBitmap();
    active_force_words_ = src.active_force_words_;
    if (dirty_tracking_enabled_) {
      dirty_sig_bits_.assign((signals_.size() + 63u) / 64u, 0ULL);
      dirty_sigs_.clear();
      dirty_sigs_overflow_ = true;
    }
    return;
  }
  const size_t n = src.val_words_.size();
  if (n > 0u) {
    const size_t bytes = n * sizeof(uint32_t);
    std::memcpy(val_words_.data(), src.val_words_.data(), bytes);
    std::memcpy(xz_words_.data(), src.xz_words_.data(), bytes);
    if (src.active_force_words_ == 0u) {
      if (active_force_words_ != 0u && !force_mask_.empty()) {
        std::fill(force_mask_.begin(), force_mask_.end(), 0u);
        std::fill(force_val_.begin(), force_val_.end(), 0u);
        std::fill(force_xz_.begin(), force_xz_.end(), 0u);
      }
    } else {
      EnsureForcePlanesAllocated();
      std::memcpy(force_mask_.data(), src.force_mask_.data(), bytes);
      std::memcpy(force_val_.data(), src.force_val_.data(), bytes);
      std::memcpy(force_xz_.data(), src.force_xz_.data(), bytes);
    }
  }
  if (active_force_words_ != 0u || src.active_force_words_ != 0u) InvalidateForceBitmap();
  active_force_words_ = src.active_force_words_;
  if (dirty_tracking_enabled_) dirty_sigs_overflow_ = true;
}

void StateBuffer::CopyAllPlanesFrom(const StateBuffer& src) {
  if (this == &src) {
    return;
  }
  CopySignalPlanesFrom(src);
  const bool arr_match = (arrays_.size() == src.arrays_.size() &&
                          array_val_words_.size() == src.array_val_words_.size() &&
                          array_layout_sig_ == src.array_layout_sig_ && arrays_ == src.arrays_ &&
                          array_init_vals_ == src.array_init_vals_);
  if (!arr_match) {
    arrays_ = src.arrays_;
    array_init_vals_ = src.array_init_vals_;
    logical_array_words_ = src.logical_array_words_;
    array_layout_sig_ = src.array_layout_sig_;
    array_val_words_ = src.array_val_words_;
    array_xz_words_ = src.array_xz_words_;
    if (!array_forces_.empty() || !src.array_forces_.empty()) {
      array_forces_ = src.array_forces_;
    }
    if (dirty_tracking_enabled_) {
      dirty_arrays_overflow_ = true;
    }
    return;
  }
  const size_t n = src.array_val_words_.size();
  if (n > 0u) {
    const size_t bytes = n * sizeof(uint32_t);
    std::memcpy(array_val_words_.data(), src.array_val_words_.data(), bytes);
    std::memcpy(array_xz_words_.data(), src.array_xz_words_.data(), bytes);
  }
  if (!array_forces_.empty() || !src.array_forces_.empty()) {
    array_forces_ = src.array_forces_;
  }
  if (dirty_tracking_enabled_) {
    dirty_arrays_overflow_ = true;
  }
}

size_t StateBuffer::SyncSelectedSignalPlanesFrom(const StateBuffer& src,
                                                 std::span<const SignalId> sigs) {
  if (this == &src) return 0u;
  if (signals_.size() != src.signals_.size() || val_words_.size() != src.val_words_.size()) {
    CopySignalPlanesFrom(src);
    return signals_.size();
  }
  const bool sync_force = (active_force_words_ != 0u || src.active_force_words_ != 0u);
  if (sync_force && src.active_force_words_ != 0u) EnsureForcePlanesAllocated();
  const bool src_has_f = !src.force_mask_.empty();
  const bool dst_has_f = !force_mask_.empty();
  size_t synced = 0u;
  for (SignalId sid : sigs) {
    if (!sid.IsValid() || sid.Index() >= src.signals_.size()) continue;
    const SignalLayout& lay = src.signals_[sid.Index()];
    const size_t off = static_cast<size_t>(lay.word_offset);
    const uint32_t wc = lay.word_count;
    bool changed = false;
    if (wc == 1u) {
      if (val_words_[off] != src.val_words_[off] || xz_words_[off] != src.xz_words_[off]) {
        val_words_[off] = src.val_words_[off];
        xz_words_[off] = src.xz_words_[off];
        changed = true;
      }
      if (sync_force && dst_has_f) {
        const uint32_t sfm = src_has_f ? src.force_mask_[off] : 0u;
        const uint32_t sfv = src_has_f ? src.force_val_[off] : 0u;
        const uint32_t sfx = src_has_f ? src.force_xz_[off] : 0u;
        if (force_mask_[off] != sfm || force_val_[off] != sfv || force_xz_[off] != sfx) {
          force_mask_[off] = sfm;
          force_val_[off] = sfv;
          force_xz_[off] = sfx;
          changed = true;
        }
      }
    } else {
      const size_t bytes = static_cast<size_t>(wc) * sizeof(uint32_t);
      if (std::memcmp(val_words_.data() + off, src.val_words_.data() + off, bytes) != 0 ||
          std::memcmp(xz_words_.data() + off, src.xz_words_.data() + off, bytes) != 0) {
        std::memcpy(val_words_.data() + off, src.val_words_.data() + off, bytes);
        std::memcpy(xz_words_.data() + off, src.xz_words_.data() + off, bytes);
        changed = true;
      }
      if (sync_force && dst_has_f) {
        if (src_has_f) {
          std::memcpy(force_mask_.data() + off, src.force_mask_.data() + off, bytes);
          std::memcpy(force_val_.data() + off, src.force_val_.data() + off, bytes);
          std::memcpy(force_xz_.data() + off, src.force_xz_.data() + off, bytes);
        } else {
          std::memset(force_mask_.data() + off, 0, bytes);
          std::memset(force_val_.data() + off, 0, bytes);
          std::memset(force_xz_.data() + off, 0, bytes);
        }
        changed = true;
      }
    }
    if (changed) ++synced;
  }
  if (src.active_force_words_ == 0u && active_force_words_ != 0u && dst_has_f) {
    std::fill(force_mask_.begin(), force_mask_.end(), 0u);
    std::fill(force_val_.begin(), force_val_.end(), 0u);
    std::fill(force_xz_.begin(), force_xz_.end(), 0u);
  }
  if (sync_force) InvalidateForceBitmap();
  active_force_words_ = src.active_force_words_;
  if (dirty_tracking_enabled_ && synced > 0u) dirty_sigs_overflow_ = true;
  return synced;
}

void StateBuffer::CopySelectedArraysFrom(const StateBuffer& src, std::span<const ArrayId> arrs) {
  if (this == &src) return;
  arrays_.resize(src.arrays_.size());
  array_init_vals_ = src.array_init_vals_;
  array_val_words_.clear();
  array_xz_words_.clear();
  logical_array_words_ = src.logical_array_words_;
  array_layout_sig_ = 0u;
  for (size_t i = 0; i < src.arrays_.size(); ++i) {
    arrays_[i] = src.arrays_[i];
    arrays_[i].storage_allocated = false;
    arrays_[i].word_offset = ArrayLayout::kUnallocatedOffset;
    array_layout_sig_ ^= HashArrayLayoutEntry(i, arrays_[i], array_init_vals_[i]);
  }
  SyncSelectedArraysFrom(src, arrs);
}

void StateBuffer::SyncSelectedArraysFrom(const StateBuffer& src, std::span<const ArrayId> arrs) {
  if (this == &src) return;
  if (arrays_.size() != src.arrays_.size()) {
    CopySelectedArraysFrom(src, arrs);
    return;
  }
  for (ArrayId aid : arrs) {
    if (!aid.IsValid() || aid.Index() >= src.arrays_.size()) continue;
    const size_t i = aid.Index();
    const ArrayLayout& slay = src.arrays_[i];
    if (!slay.storage_allocated) continue;
    if (!arrays_[i].storage_allocated && !EnsureArrayAllocated(i).has_value()) continue;
    const size_t bytes =
        static_cast<size_t>(slay.elem_count) * static_cast<size_t>(slay.elem_word_count) * 4u;
    if (bytes > 0u) {
      std::memcpy(array_val_words_.data() + arrays_[i].word_offset,
                  src.array_val_words_.data() + slay.word_offset, bytes);
      std::memcpy(array_xz_words_.data() + arrays_[i].word_offset,
                  src.array_xz_words_.data() + slay.word_offset, bytes);
    }
  }
  if (!array_forces_.empty() || !src.array_forces_.empty()) array_forces_ = src.array_forces_;
  if (dirty_tracking_enabled_) dirty_arrays_overflow_ = true;
}

bool StateBuffer::operator==(const StateBuffer& rhs) const noexcept {
  if (signals_ != rhs.signals_ || val_words_ != rhs.val_words_ || xz_words_ != rhs.xz_words_ ||
      active_force_words_ != rhs.active_force_words_) {
    return false;
  }
  if (active_force_words_ != 0u && (force_mask_ != rhs.force_mask_ ||
                                    force_val_ != rhs.force_val_ || force_xz_ != rhs.force_xz_)) {
    return false;
  }
  if (arrays_.size() != rhs.arrays_.size() || array_forces_.size() != rhs.array_forces_.size()) {
    return false;
  }
  if (!array_forces_.empty() && array_forces_ != rhs.array_forces_) {
    return false;
  }
  if (arrays_ == rhs.arrays_ && array_val_words_ == rhs.array_val_words_ &&
      array_xz_words_ == rhs.array_xz_words_) {
    for (size_t i = 0; i < arrays_.size(); ++i) {
      if (!arrays_[i].storage_allocated && array_init_vals_[i] != rhs.array_init_vals_[i]) {
        return false;
      }
    }
    return true;
  }
  for (size_t i = 0; i < arrays_.size(); ++i) {
    const ArrayLayout& a = arrays_[i];
    const ArrayLayout& b = rhs.arrays_[i];
    if (a.elem_word_count != b.elem_word_count || a.elem_width != b.elem_width ||
        a.elem_count != b.elem_count || a.is_signed != b.is_signed ||
        a.four_state != b.four_state) {
      return false;
    }
    if (!a.storage_allocated && !b.storage_allocated) {
      if (array_init_vals_[i] != rhs.array_init_vals_[i]) {
        return false;
      }
      continue;
    }
    const size_t ewc = a.elem_word_count;
    if (a.storage_allocated && b.storage_allocated) {
      const size_t total = static_cast<size_t>(a.elem_count) * ewc;
      if (total > 0u) {
        const size_t bytes = total * sizeof(uint32_t);
        if (std::memcmp(array_val_words_.data() + a.word_offset,
                        rhs.array_val_words_.data() + b.word_offset, bytes) != 0 ||
            std::memcmp(array_xz_words_.data() + a.word_offset,
                        rhs.array_xz_words_.data() + b.word_offset, bytes) != 0) {
          return false;
        }
      }
      continue;
    }
    const StateBuffer& alloc_buf = a.storage_allocated ? *this : rhs;
    const ArrayLayout& alloc_lay = a.storage_allocated ? a : b;
    const Logic4& lazy_init = a.storage_allocated ? rhs.array_init_vals_[i] : array_init_vals_[i];
    const auto init_v = lazy_init.ValWords();
    const auto init_x = lazy_init.XzWords();
    for (uint32_t e = 0; e < a.elem_count; ++e) {
      const size_t base = static_cast<size_t>(alloc_lay.word_offset) + static_cast<size_t>(e) * ewc;
      for (size_t w = 0; w < ewc; ++w) {
        if (alloc_buf.array_val_words_[base + w] != init_v[w] ||
            alloc_buf.array_xz_words_[base + w] != init_x[w]) {
          return false;
        }
      }
    }
  }
  return true;
}

Result<Logic4> StateBuffer::ReadArrayElemDriven(ArrayId id, uint32_t flat_index) const {
  if (!id.IsValid() || id.Index() >= arrays_.size()) {
    return std::unexpected(
        Error::Make(ErrorCode::kSignalNotFound, fmt::format("invalid ArrayId({})", id.raw)));
  }
  const ArrayLayout& lay = arrays_[id.Index()];
  if (flat_index >= lay.elem_count) {
    return lay.four_state ? Logic4::AllX(lay.elem_width, lay.is_signed)
                          : Logic4::Zero(lay.elem_width, lay.is_signed);
  }
  if (!lay.storage_allocated) {
    return array_init_vals_[id.Index()];
  }
  const size_t base = static_cast<size_t>(lay.word_offset) +
                      static_cast<size_t>(flat_index) * static_cast<size_t>(lay.elem_word_count);
  if (lay.elem_word_count == 1u) {
    return Logic4::FromWordPair(lay.elem_width, lay.is_signed, array_val_words_[base],
                                array_xz_words_[base]);
  }
  return Logic4::FromPlanesSpan(lay.elem_width, lay.is_signed,
                                {array_val_words_.data() + base, lay.elem_word_count},
                                {array_xz_words_.data() + base, lay.elem_word_count});
}

bool StateBuffer::IsArrayElemForced(ArrayId id, uint32_t flat_index) const noexcept {
  if (array_forces_.empty() || !id.IsValid() || id.Index() >= arrays_.size()) {
    return false;
  }
  return array_forces_.contains(MakeArrayForceKey(id, flat_index));
}

Result<bool> StateBuffer::ForceArrayElem(ArrayId id, uint32_t flat_index, const Logic4& value) {
  if (!id.IsValid() || id.Index() >= arrays_.size()) {
    return std::unexpected(
        Error::Make(ErrorCode::kSignalNotFound, fmt::format("invalid ArrayId({})", id.raw)));
  }
  const ArrayLayout& lay = arrays_[id.Index()];
  if (flat_index >= lay.elem_count) {
    return false;
  }
  SVPP_ASSIGN_OR_RETURN(const Logic4 prev, ReadArrayElem(id, flat_index));
  Logic4 sized = value.Resize(lay.elem_width, lay.is_signed);
  if (!lay.four_state) {
    sized = sized.ToTwoState();
  }
  const bool changed = (prev != sized);
  array_forces_.insert_or_assign(MakeArrayForceKey(id, flat_index), std::move(sized));
  if (dirty_tracking_enabled_) {
    MarkArrayElemDirty(id, flat_index);
  }
  return changed;
}

Result<bool> StateBuffer::ReleaseArrayElem(ArrayId id, uint32_t flat_index,
                                           bool hold_forced_value) {
  if (!id.IsValid() || id.Index() >= arrays_.size()) {
    return std::unexpected(
        Error::Make(ErrorCode::kSignalNotFound, fmt::format("invalid ArrayId({})", id.raw)));
  }
  const ArrayLayout& lay = arrays_[id.Index()];
  if (flat_index >= lay.elem_count || array_forces_.empty()) {
    return false;
  }
  const auto it = array_forces_.find(MakeArrayForceKey(id, flat_index));
  if (it == array_forces_.end()) {
    return false;
  }
  const Logic4 old_eff = std::move(it->second);
  array_forces_.erase(it);
  if (hold_forced_value) {
    const auto wr = WriteArrayElem(id, flat_index, old_eff);
    if (!wr.has_value()) {
      return std::unexpected(wr.error());
    }
  }
  SVPP_ASSIGN_OR_RETURN(const Logic4 new_eff, ReadArrayElemDriven(id, flat_index));
  if (dirty_tracking_enabled_) {
    MarkArrayElemDirty(id, flat_index);
  }
  return old_eff != new_eff;
}

}  // namespace svpp
