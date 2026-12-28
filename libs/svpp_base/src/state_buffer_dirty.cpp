/// @file state_buffer_dirty.cpp
/// @brief Incremental dirty-signal and dirty-array tracking and plane synchronization
///        for `svpp::StateBuffer`.

#include <algorithm>
#include <cstring>

#include "svpp/base/state_buffer.hpp"

namespace svpp {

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
  for (uint32_t sig_idx : src.dirty_sigs_) {
    const SignalLayout& lay = src.signals_[sig_idx];
    const size_t off = static_cast<size_t>(lay.word_offset);
    const uint32_t wc = lay.word_count;
    if (wc == 1u) {
      val_words_[off] = src.val_words_[off];
      xz_words_[off] = src.xz_words_[off];
      if (sync_force) {
        force_mask_[off] = src.force_mask_[off];
        force_val_[off] = src.force_val_[off];
        force_xz_[off] = src.force_xz_[off];
      }
    } else {
      const size_t bytes = static_cast<size_t>(wc) * sizeof(uint32_t);
      std::memcpy(val_words_.data() + off, src.val_words_.data() + off, bytes);
      std::memcpy(xz_words_.data() + off, src.xz_words_.data() + off, bytes);
      if (sync_force) {
        std::memcpy(force_mask_.data() + off, src.force_mask_.data() + off, bytes);
        std::memcpy(force_val_.data() + off, src.force_val_.data() + off, bytes);
        std::memcpy(force_xz_.data() + off, src.force_xz_.data() + off, bytes);
      }
    }
    const size_t w = static_cast<size_t>(sig_idx) >> 6u;
    if (w < src.dirty_sig_bits_.size()) {
      src.dirty_sig_bits_[w] = 0ULL;
    }
  }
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
                          array_val_words_.size() == src.array_val_words_.size());
  if (!arr_match || !src.dirty_tracking_enabled_ || src.dirty_arrays_overflow_) {
    if (!arr_match) {
      arrays_ = src.arrays_;
      array_val_words_ = src.array_val_words_;
      array_xz_words_ = src.array_xz_words_;
    } else if (!src.array_val_words_.empty()) {
      const size_t bytes = src.array_val_words_.size() * sizeof(uint32_t);
      std::memcpy(array_val_words_.data(), src.array_val_words_.data(), bytes);
      std::memcpy(array_xz_words_.data(), src.array_xz_words_.data(), bytes);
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
  const bool any_arr = !src.dirty_array_elems_.empty();
  src.dirty_array_elems_.clear();
  src.dirty_arrays_overflow_ = false;
  if (dirty_tracking_enabled_ && any_arr) {
    dirty_arrays_overflow_ = true;
  }
  return synced_sigs;
}

}  // namespace svpp
