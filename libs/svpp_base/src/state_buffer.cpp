/// @file state_buffer.cpp
/// @brief Implementation of planar SoA `StateBuffer` storage, force/release
///        blending, unpacked array access, and `DesignLayoutCertificate`.

#include "svpp/base/state_buffer.hpp"

#include <fmt/format.h>

#include <algorithm>
#include <array>
#include <cstring>
#include <limits>
#include <utility>

namespace svpp {

void StateBuffer::ReserveSignals(size_t signal_count, size_t total_words) {
  signals_.reserve(signal_count);
  val_words_.reserve(total_words);
  xz_words_.reserve(total_words);
  force_mask_.reserve(total_words);
  force_val_.reserve(total_words);
  force_xz_.reserve(total_words);
}

void StateBuffer::ReserveArrays(size_t array_count, size_t total_words) {
  arrays_.reserve(array_count);
  array_val_words_.reserve(total_words);
  array_xz_words_.reserve(total_words);
}

SignalId StateBuffer::AddSignal(uint32_t width, bool is_signed, bool four_state,
                                const Logic4& init) {
  constexpr uint32_t kMaxIndex = std::numeric_limits<uint32_t>::max();
  if (signals_.size() >= kMaxIndex) {
    return SignalId::Invalid();
  }
  const uint32_t w = width == 0 ? 1u : width;
  const size_t wc_sz = WordCount(w);
  const uint64_t max_words =
      std::min<uint64_t>(kMaxPlanarWords, std::numeric_limits<size_t>::max() / sizeof(uint32_t));
  const uint64_t cur_words = static_cast<uint64_t>(val_words_.size());
  if (wc_sz == 0u || wc_sz > kMaxIndex || cur_words > max_words ||
      static_cast<uint64_t>(wc_sz) > max_words - cur_words) {
    return SignalId::Invalid();
  }
  const auto wc = static_cast<uint32_t>(wc_sz);
  const uint64_t offset = cur_words;

  Logic4 sized = init.Resize(w, is_signed);
  if (!four_state) {
    sized = sized.ToTwoState();
  }

  val_words_.insert(val_words_.end(), sized.ValWords().begin(), sized.ValWords().end());
  xz_words_.insert(xz_words_.end(), sized.XzWords().begin(), sized.XzWords().end());
  force_mask_.resize(val_words_.size(), 0u);
  force_val_.resize(val_words_.size(), 0u);
  force_xz_.resize(val_words_.size(), 0u);

  const SignalId id(static_cast<uint32_t>(signals_.size()));
  signals_.push_back(SignalLayout{
      .word_offset = offset,
      .word_count = wc,
      .width = w,
      .is_signed = is_signed,
      .four_state = four_state,
  });
  if (dirty_tracking_enabled_) {
    const size_t need_words = (signals_.size() + 63u) / 64u;
    if (dirty_sig_bits_.size() < need_words) {
      dirty_sig_bits_.resize(need_words, 0ULL);
    }
    MarkSignalDirty(id);
  }
  return id;
}

ArrayId StateBuffer::AddArray(uint32_t elem_width, uint32_t elem_count, bool is_signed,
                              bool four_state, const Logic4& elem_init) {
  constexpr uint32_t kMaxIndex = std::numeric_limits<uint32_t>::max();
  if (arrays_.size() >= kMaxIndex) {
    return ArrayId::Invalid();
  }
  const uint32_t w = elem_width == 0 ? 1u : elem_width;
  const size_t ewc_sz = WordCount(w);
  const uint64_t max_words =
      std::min<uint64_t>(kMaxPlanarWords, std::numeric_limits<size_t>::max() / sizeof(uint32_t));
  const uint64_t cur_words = static_cast<uint64_t>(array_val_words_.size());
  if (ewc_sz == 0u || ewc_sz > kMaxIndex || cur_words > max_words) {
    return ArrayId::Invalid();
  }
  const auto ewc = static_cast<uint32_t>(ewc_sz);
  const uint64_t total_words_u64 = static_cast<uint64_t>(ewc) * static_cast<uint64_t>(elem_count);
  if (total_words_u64 > max_words - cur_words) {
    return ArrayId::Invalid();
  }
  const uint64_t offset = cur_words;
  const auto total_words = static_cast<size_t>(total_words_u64);

  Logic4 sized = elem_init.Resize(w, is_signed);
  if (!four_state) {
    sized = sized.ToTwoState();
  }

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
    const auto init_val = sized.ValWords();
    const auto init_xz = sized.XzWords();
    if (ewc == 1u) {
      std::fill_n(val_dst, elem_count, init_val[0]);
      std::fill_n(xz_dst, elem_count, init_xz[0]);
    } else {
      const size_t ewc_bytes = static_cast<size_t>(ewc) * sizeof(uint32_t);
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

  const ArrayId id(static_cast<uint32_t>(arrays_.size()));
  arrays_.push_back(ArrayLayout{
      .word_offset = offset,
      .elem_word_count = ewc,
      .elem_width = w,
      .elem_count = elem_count,
      .is_signed = is_signed,
      .four_state = four_state,
  });
  if (dirty_tracking_enabled_) {
    dirty_arrays_overflow_ = true;
  }
  return id;
}

Result<Logic4> StateBuffer::ReadEffective(SignalId id) const {
  if (!id.IsValid() || id.Index() >= signals_.size()) {
    return std::unexpected(
        Error::Make(ErrorCode::kSignalNotFound, fmt::format("invalid SignalId({})", id.raw)));
  }
  const SignalLayout& lay = signals_[id.Index()];
  if (lay.word_count == 1u) {
    const size_t idx = lay.word_offset;
    const uint32_t fm = force_mask_[idx];
    const uint32_t v = (val_words_[idx] & ~fm) | (force_val_[idx] & fm);
    const uint32_t x = (xz_words_[idx] & ~fm) | (force_xz_[idx] & fm);
    return Logic4::FromWordPair(lay.width, lay.is_signed, v, x);
  }
  if (lay.word_count <= Logic4::kInlineWords) {
    std::array<uint32_t, Logic4::kInlineWords> v{};
    std::array<uint32_t, Logic4::kInlineWords> x{};
    for (uint32_t i = 0; i < lay.word_count; ++i) {
      const size_t idx = static_cast<size_t>(lay.word_offset) + i;
      const uint32_t fm = force_mask_[idx];
      v[i] = (val_words_[idx] & ~fm) | (force_val_[idx] & fm);
      x[i] = (xz_words_[idx] & ~fm) | (force_xz_[idx] & fm);
    }
    return Logic4::FromPlanesSpan(lay.width, lay.is_signed, {v.data(), lay.word_count},
                                  {x.data(), lay.word_count});
  }
  std::vector<uint32_t> v(lay.word_count);
  std::vector<uint32_t> x(lay.word_count);
  for (uint32_t i = 0; i < lay.word_count; ++i) {
    const size_t idx = static_cast<size_t>(lay.word_offset) + i;
    const uint32_t fm = force_mask_[idx];
    v[i] = (val_words_[idx] & ~fm) | (force_val_[idx] & fm);
    x[i] = (xz_words_[idx] & ~fm) | (force_xz_[idx] & fm);
  }
  return Logic4::FromPlanesSpan(lay.width, lay.is_signed, v, x);
}

Bit4 StateBuffer::ReadEffectiveBit(SignalId id, int64_t bit_idx) const noexcept {
  if (!id.IsValid() || id.Index() >= signals_.size()) {
    return Bit4::kX;
  }
  const SignalLayout& lay = signals_[id.Index()];
  if (bit_idx < 0 || std::cmp_greater_equal(bit_idx, lay.width)) {
    return Bit4::kX;
  }
  const auto ub = static_cast<uint32_t>(bit_idx);
  const size_t idx = static_cast<size_t>(lay.word_offset) + (ub / 32u);
  const uint32_t bi = ub % 32u;
  const uint32_t fm = force_mask_[idx];
  const uint32_t eff_v = (val_words_[idx] & ~fm) | (force_val_[idx] & fm);
  const uint32_t eff_x = (xz_words_[idx] & ~fm) | (force_xz_[idx] & fm);
  const bool v = ((eff_v >> bi) & 1u) != 0u;
  const bool x = ((eff_x >> bi) & 1u) != 0u;
  if (!x) {
    return v ? Bit4::kOne : Bit4::kZero;
  }
  return v ? Bit4::kZ : Bit4::kX;
}

Result<Logic4> StateBuffer::ReadDriven(SignalId id) const {
  if (!id.IsValid() || id.Index() >= signals_.size()) {
    return std::unexpected(
        Error::Make(ErrorCode::kSignalNotFound, fmt::format("invalid SignalId({})", id.raw)));
  }
  const SignalLayout& lay = signals_[id.Index()];
  if (lay.word_count == 1u) {
    const size_t idx = lay.word_offset;
    return Logic4::FromWordPair(lay.width, lay.is_signed, val_words_[idx], xz_words_[idx]);
  }
  const size_t off = lay.word_offset;
  return Logic4::FromPlanesSpan(lay.width, lay.is_signed, {val_words_.data() + off, lay.word_count},
                                {xz_words_.data() + off, lay.word_count});
}

bool StateBuffer::HasUnknown(SignalId id) const noexcept {
  if (!id.IsValid() || id.Index() >= signals_.size()) {
    return false;
  }
  const SignalLayout& lay = signals_[id.Index()];
  for (uint32_t i = 0; i < lay.word_count; ++i) {
    const size_t idx = static_cast<size_t>(lay.word_offset) + i;
    const uint32_t fm = force_mask_[idx];
    const uint32_t eff_xz = (xz_words_[idx] & ~fm) | (force_xz_[idx] & fm);
    if (eff_xz != 0u) {
      return true;
    }
  }
  return false;
}

bool StateBuffer::IsForced(SignalId id) const noexcept {
  if (!id.IsValid() || id.Index() >= signals_.size()) {
    return false;
  }
  const SignalLayout& lay = signals_[id.Index()];
  for (uint32_t i = 0; i < lay.word_count; ++i) {
    if (force_mask_[static_cast<size_t>(lay.word_offset) + i] != 0u) {
      return true;
    }
  }
  return false;
}

size_t StateBuffer::ForcedSignalCount() const noexcept {
  size_t count = 0;
  for (uint32_t i = 0; i < signals_.size(); ++i) {
    if (IsForced(SignalId(i))) {
      ++count;
    }
  }
  return count;
}

Result<bool> StateBuffer::Deposit(SignalId id, const Logic4& value) {
  if (!id.IsValid() || id.Index() >= signals_.size()) {
    return std::unexpected(
        Error::Make(ErrorCode::kSignalNotFound, fmt::format("invalid SignalId({})", id.raw)));
  }
  const SignalLayout& lay = signals_[id.Index()];
  const bool exact = (value.Width() == lay.width && value.IsSigned() == lay.is_signed &&
                      (lay.four_state || value.IsKnown()));
  Logic4 tmp;
  const Logic4* src = &value;
  if (!exact) {
    tmp = value.Resize(lay.width, lay.is_signed);
    if (!lay.four_state) {
      tmp = tmp.ToTwoState();
    }
    src = &tmp;
  }
  bool changed = false;
  bool driven_mutated = false;
  const auto new_v = src->ValWords();
  const auto new_x = src->XzWords();
  for (uint32_t i = 0; i < lay.word_count; ++i) {
    const size_t idx = static_cast<size_t>(lay.word_offset) + i;
    const uint32_t fm = force_mask_[idx];
    const uint32_t old_eff_v = (val_words_[idx] & ~fm) | (force_val_[idx] & fm);
    const uint32_t old_eff_x = (xz_words_[idx] & ~fm) | (force_xz_[idx] & fm);
    if (val_words_[idx] != new_v[i] || xz_words_[idx] != new_x[i]) {
      driven_mutated = true;
    }
    val_words_[idx] = new_v[i];
    xz_words_[idx] = new_x[i];
    const uint32_t new_eff_v = (val_words_[idx] & ~fm) | (force_val_[idx] & fm);
    const uint32_t new_eff_x = (xz_words_[idx] & ~fm) | (force_xz_[idx] & fm);
    if (old_eff_v != new_eff_v || old_eff_x != new_eff_x) {
      changed = true;
    }
  }
  if (dirty_tracking_enabled_ && (changed || driven_mutated)) {
    MarkSignalDirty(id);
  }
  return changed;
}

Result<bool> StateBuffer::DepositWithChange(SignalId id, const Logic4& value, Logic4& prev_eff,
                                            Logic4& new_eff) {
  if (!id.IsValid() || id.Index() >= signals_.size()) {
    return std::unexpected(
        Error::Make(ErrorCode::kSignalNotFound, fmt::format("invalid SignalId({})", id.raw)));
  }
  const SignalLayout& lay = signals_[id.Index()];
  const bool exact = (value.Width() == lay.width && value.IsSigned() == lay.is_signed &&
                      (lay.four_state || value.IsKnown()));
  Logic4 tmp;
  const Logic4* src = &value;
  if (!exact) {
    tmp = value.Resize(lay.width, lay.is_signed);
    if (!lay.four_state) {
      tmp = tmp.ToTwoState();
    }
    src = &tmp;
  }
  const auto new_v = src->ValWords();
  const auto new_x = src->XzWords();
  if (lay.word_count == 1u) {
    const size_t idx = lay.word_offset;
    const uint32_t fm = force_mask_[idx];
    const uint32_t prev_v = val_words_[idx];
    const uint32_t prev_x = xz_words_[idx];
    const uint32_t old_eff_v = (prev_v & ~fm) | (force_val_[idx] & fm);
    const uint32_t old_eff_x = (prev_x & ~fm) | (force_xz_[idx] & fm);
    val_words_[idx] = new_v[0];
    xz_words_[idx] = new_x[0];
    if (dirty_tracking_enabled_ && (prev_v != new_v[0] || prev_x != new_x[0])) {
      MarkSignalDirty(id);
    }
    const uint32_t cur_eff_v = (val_words_[idx] & ~fm) | (force_val_[idx] & fm);
    const uint32_t cur_eff_x = (xz_words_[idx] & ~fm) | (force_xz_[idx] & fm);
    if (old_eff_v == cur_eff_v && old_eff_x == cur_eff_x) {
      return false;
    }
    prev_eff = Logic4::FromWordPair(lay.width, lay.is_signed, old_eff_v, old_eff_x);
    new_eff = Logic4::FromWordPair(lay.width, lay.is_signed, cur_eff_v, cur_eff_x);
    return true;
  }

  std::array<uint32_t, Logic4::kInlineWords> ov_buf{};
  std::array<uint32_t, Logic4::kInlineWords> ox_buf{};
  std::array<uint32_t, Logic4::kInlineWords> nv_buf{};
  std::array<uint32_t, Logic4::kInlineWords> nx_buf{};
  std::vector<uint32_t> ov_heap;
  std::vector<uint32_t> ox_heap;
  std::vector<uint32_t> nv_heap;
  std::vector<uint32_t> nx_heap;
  uint32_t* ov = ov_buf.data();
  uint32_t* ox = ox_buf.data();
  uint32_t* nv = nv_buf.data();
  uint32_t* nx = nx_buf.data();
  if (lay.word_count > Logic4::kInlineWords) {
    ov_heap.resize(lay.word_count);
    ox_heap.resize(lay.word_count);
    nv_heap.resize(lay.word_count);
    nx_heap.resize(lay.word_count);
    ov = ov_heap.data();
    ox = ox_heap.data();
    nv = nv_heap.data();
    nx = nx_heap.data();
  }
  bool changed = false;
  bool driven_mutated = false;
  for (uint32_t i = 0; i < lay.word_count; ++i) {
    const size_t idx = static_cast<size_t>(lay.word_offset) + i;
    const uint32_t fm = force_mask_[idx];
    ov[i] = (val_words_[idx] & ~fm) | (force_val_[idx] & fm);
    ox[i] = (xz_words_[idx] & ~fm) | (force_xz_[idx] & fm);
    if (val_words_[idx] != new_v[i] || xz_words_[idx] != new_x[i]) {
      driven_mutated = true;
    }
    val_words_[idx] = new_v[i];
    xz_words_[idx] = new_x[i];
    nv[i] = (val_words_[idx] & ~fm) | (force_val_[idx] & fm);
    nx[i] = (xz_words_[idx] & ~fm) | (force_xz_[idx] & fm);
    if (ov[i] != nv[i] || ox[i] != nx[i]) {
      changed = true;
    }
  }
  if (dirty_tracking_enabled_ && (changed || driven_mutated)) {
    MarkSignalDirty(id);
  }
  if (!changed) {
    return false;
  }
  prev_eff =
      Logic4::FromPlanesSpan(lay.width, lay.is_signed, {ov, lay.word_count}, {ox, lay.word_count});
  new_eff =
      Logic4::FromPlanesSpan(lay.width, lay.is_signed, {nv, lay.word_count}, {nx, lay.word_count});
  return true;
}

Result<bool> StateBuffer::Force(SignalId id, const Logic4& value) {
  if (!id.IsValid() || id.Index() >= signals_.size()) {
    return std::unexpected(
        Error::Make(ErrorCode::kSignalNotFound, fmt::format("invalid SignalId({})", id.raw)));
  }
  const SignalLayout& lay = signals_[id.Index()];
  Logic4 sized = value.Resize(lay.width, lay.is_signed);
  if (!lay.four_state) {
    sized = sized.ToTwoState();
  }
  bool changed = false;
  const auto new_v = sized.ValWords();
  const auto new_x = sized.XzWords();
  for (uint32_t i = 0; i < lay.word_count; ++i) {
    const size_t idx = static_cast<size_t>(lay.word_offset) + i;
    const uint32_t old_fm = force_mask_[idx];
    const uint32_t old_eff_v = (val_words_[idx] & ~old_fm) | (force_val_[idx] & old_fm);
    const uint32_t old_eff_x = (xz_words_[idx] & ~old_fm) | (force_xz_[idx] & old_fm);

    const uint32_t word_mask = (i + 1 == lay.word_count) ? TopWordMask(lay.width) : 0xFFFF'FFFFu;
    if (old_fm == 0u && word_mask != 0u) {
      ++active_force_words_;
    }
    force_mask_[idx] = word_mask;
    force_val_[idx] = new_v[i];
    force_xz_[idx] = new_x[i];

    const uint32_t new_eff_v = (val_words_[idx] & ~word_mask) | (force_val_[idx] & word_mask);
    const uint32_t new_eff_x = (xz_words_[idx] & ~word_mask) | (force_xz_[idx] & word_mask);
    if (old_eff_v != new_eff_v || old_eff_x != new_eff_x) {
      changed = true;
    }
  }
  if (dirty_tracking_enabled_) {
    MarkSignalDirty(id);
  }
  return changed;
}

Result<bool> StateBuffer::ForceSlice(SignalId id, uint32_t lsb, uint32_t width,
                                     const Logic4& value) {
  if (!id.IsValid() || id.Index() >= signals_.size()) {
    return std::unexpected(
        Error::Make(ErrorCode::kSignalNotFound, fmt::format("invalid SignalId({})", id.raw)));
  }
  const SignalLayout& lay = signals_[id.Index()];
  if (width == 0u || lsb >= lay.width) {
    return false;
  }
  const uint32_t eff_w = std::min(width, lay.width - lsb);
  Logic4 sized = value.Resize(eff_w, false);
  if (!lay.four_state) {
    sized = sized.ToTwoState();
  }
  bool changed = false;
  for (uint32_t b = 0u; b < eff_w; ++b) {
    const uint32_t dst_bit = lsb + b;
    const size_t idx = static_cast<size_t>(lay.word_offset) + (dst_bit / 32u);
    const uint32_t bit_mask = 1u << (dst_bit % 32u);
    const uint32_t old_fm = force_mask_[idx];
    const uint32_t old_eff_v =
        ((val_words_[idx] & ~old_fm) | (force_val_[idx] & old_fm)) & bit_mask;
    const uint32_t old_eff_x = ((xz_words_[idx] & ~old_fm) | (force_xz_[idx] & old_fm)) & bit_mask;

    const Bit4 sb = sized.Bit(b);
    const bool bv = (sb == Bit4::kOne || sb == Bit4::kZ);
    const bool bx = (sb == Bit4::kX || sb == Bit4::kZ);

    force_mask_[idx] |= bit_mask;
    if (old_fm == 0u && force_mask_[idx] != 0u) {
      ++active_force_words_;
    }
    if (bv) {
      force_val_[idx] |= bit_mask;
    } else {
      force_val_[idx] &= ~bit_mask;
    }
    if (bx) {
      force_xz_[idx] |= bit_mask;
    } else {
      force_xz_[idx] &= ~bit_mask;
    }

    const uint32_t new_eff_v = bv ? bit_mask : 0u;
    const uint32_t new_eff_x = bx ? bit_mask : 0u;
    if (old_eff_v != new_eff_v || old_eff_x != new_eff_x) {
      changed = true;
    }
  }
  if (dirty_tracking_enabled_) {
    MarkSignalDirty(id);
  }
  return changed;
}

Result<bool> StateBuffer::Release(SignalId id, bool hold_forced_value) {
  if (!id.IsValid() || id.Index() >= signals_.size()) {
    return std::unexpected(
        Error::Make(ErrorCode::kSignalNotFound, fmt::format("invalid SignalId({})", id.raw)));
  }
  const SignalLayout& lay = signals_[id.Index()];
  bool changed = false;
  bool any_released = false;
  for (uint32_t i = 0; i < lay.word_count; ++i) {
    const size_t idx = static_cast<size_t>(lay.word_offset) + i;
    const uint32_t old_fm = force_mask_[idx];
    if (old_fm == 0u) {
      continue;
    }
    any_released = true;
    const uint32_t old_eff_v = (val_words_[idx] & ~old_fm) | (force_val_[idx] & old_fm);
    const uint32_t old_eff_x = (xz_words_[idx] & ~old_fm) | (force_xz_[idx] & old_fm);
    if (hold_forced_value) {
      val_words_[idx] = old_eff_v;
      xz_words_[idx] = old_eff_x;
    }
    force_mask_[idx] = 0u;
    force_val_[idx] = 0u;
    force_xz_[idx] = 0u;
    --active_force_words_;
    if (old_eff_v != val_words_[idx] || old_eff_x != xz_words_[idx]) {
      changed = true;
    }
  }
  if (dirty_tracking_enabled_ && any_released) {
    MarkSignalDirty(id);
  }
  return changed;
}

Result<bool> StateBuffer::ReleaseSlice(SignalId id, uint32_t lsb, uint32_t width,
                                       bool hold_forced_value) {
  if (!id.IsValid() || id.Index() >= signals_.size()) {
    return std::unexpected(
        Error::Make(ErrorCode::kSignalNotFound, fmt::format("invalid SignalId({})", id.raw)));
  }
  const SignalLayout& lay = signals_[id.Index()];
  if (width == 0u || lsb >= lay.width) {
    return false;
  }
  const uint32_t eff_w = std::min(width, lay.width - lsb);
  bool changed = false;
  bool any_released = false;
  for (uint32_t b = 0u; b < eff_w; ++b) {
    const uint32_t dst_bit = lsb + b;
    const size_t idx = static_cast<size_t>(lay.word_offset) + (dst_bit / 32u);
    const uint32_t bit_mask = 1u << (dst_bit % 32u);
    const uint32_t old_fm = force_mask_[idx];
    if ((old_fm & bit_mask) == 0u) {
      continue;
    }
    any_released = true;
    const uint32_t old_eff_v = force_val_[idx] & bit_mask;
    const uint32_t old_eff_x = force_xz_[idx] & bit_mask;
    if (hold_forced_value) {
      val_words_[idx] = (val_words_[idx] & ~bit_mask) | old_eff_v;
      xz_words_[idx] = (xz_words_[idx] & ~bit_mask) | old_eff_x;
    }
    force_mask_[idx] &= ~bit_mask;
    if (force_mask_[idx] == 0u) {
      --active_force_words_;
    }
    force_val_[idx] &= ~bit_mask;
    force_xz_[idx] &= ~bit_mask;
    const uint32_t new_eff_v = val_words_[idx] & bit_mask;
    const uint32_t new_eff_x = xz_words_[idx] & bit_mask;
    if (old_eff_v != new_eff_v || old_eff_x != new_eff_x) {
      changed = true;
    }
  }
  if (dirty_tracking_enabled_ && any_released) {
    MarkSignalDirty(id);
  }
  return changed;
}

Result<Logic4> StateBuffer::ReadArrayElem(ArrayId id, uint32_t flat_index) const {
  if (!id.IsValid() || id.Index() >= arrays_.size()) {
    return std::unexpected(
        Error::Make(ErrorCode::kSignalNotFound, fmt::format("invalid ArrayId({})", id.raw)));
  }
  const ArrayLayout& lay = arrays_[id.Index()];
  if (flat_index >= lay.elem_count) {
    return lay.four_state ? Logic4::AllX(lay.elem_width, lay.is_signed)
                          : Logic4::Zero(lay.elem_width, lay.is_signed);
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

Result<bool> StateBuffer::WriteArrayElem(ArrayId id, uint32_t flat_index, const Logic4& value) {
  if (!id.IsValid() || id.Index() >= arrays_.size()) {
    return std::unexpected(
        Error::Make(ErrorCode::kSignalNotFound, fmt::format("invalid ArrayId({})", id.raw)));
  }
  const ArrayLayout& lay = arrays_[id.Index()];
  if (flat_index >= lay.elem_count) {
    return false;
  }
  Logic4 sized = value.Resize(lay.elem_width, lay.is_signed);
  if (!lay.four_state) {
    sized = sized.ToTwoState();
  }
  const size_t base = static_cast<size_t>(lay.word_offset) +
                      static_cast<size_t>(flat_index) * static_cast<size_t>(lay.elem_word_count);
  bool changed = false;
  const auto new_v = sized.ValWords();
  const auto new_x = sized.XzWords();
  for (uint32_t i = 0; i < lay.elem_word_count; ++i) {
    if (array_val_words_[base + i] != new_v[i] || array_xz_words_[base + i] != new_x[i]) {
      array_val_words_[base + i] = new_v[i];
      array_xz_words_[base + i] = new_x[i];
      changed = true;
    }
  }
  if (dirty_tracking_enabled_ && changed) {
    MarkArrayElemDirty(id, flat_index);
  }
  return changed;
}

bool DesignLayoutCertificate::Covers(const StateBuffer& buf) const noexcept {
  return valid && buf.SignalCount() == signal_count && buf.ArrayCount() == array_count &&
         buf.ValWords().size() == total_signal_words &&
         buf.XzWords().size() == total_signal_words &&
         buf.ForceMaskWords().size() == total_signal_words &&
         buf.ArrayValWords().size() == total_array_words &&
         buf.ArrayXzWords().size() == total_array_words;
}

Result<DesignLayoutCertificate> StateBuffer::BuildLayoutCertificate() const {
  if (val_words_.size() != xz_words_.size() || val_words_.size() != force_mask_.size() ||
      val_words_.size() != force_val_.size() || val_words_.size() != force_xz_.size()) {
    return std::unexpected(
        Error::Make(ErrorCode::kInternal, "StateBuffer planar signal vectors differ in length"));
  }
  if (array_val_words_.size() != array_xz_words_.size()) {
    return std::unexpected(
        Error::Make(ErrorCode::kInternal, "StateBuffer planar array vectors differ in length"));
  }
  if (val_words_.size() > kMaxPlanarWords || array_val_words_.size() > kMaxPlanarWords ||
      signals_.size() >= std::numeric_limits<uint32_t>::max() ||
      arrays_.size() >= std::numeric_limits<uint32_t>::max()) {
    return std::unexpected(
        Error::Make(ErrorCode::kInternal, "StateBuffer exceeds planar layout ceiling"));
  }

  const auto total_sig_words = static_cast<uint64_t>(val_words_.size());
  uint64_t prev_sig_end = 0u;
  for (size_t i = 0; i < signals_.size(); ++i) {
    const SignalLayout& lay = signals_[i];
    // Overflow-safe check matching `KernelSafety.layoutCertValid`.
    if (lay.word_count == 0u || lay.word_offset > total_sig_words ||
        lay.word_count > total_sig_words - lay.word_offset || lay.word_offset < prev_sig_end) {
      return std::unexpected(
          Error::Make(ErrorCode::kInternal,
                      fmt::format("StateBuffer layout certificate violation on SignalId({})", i)));
    }
    prev_sig_end = lay.word_offset + static_cast<uint64_t>(lay.word_count);
  }

  const auto total_arr_words = static_cast<uint64_t>(array_val_words_.size());
  uint64_t prev_arr_end = 0u;
  for (size_t i = 0; i < arrays_.size(); ++i) {
    const ArrayLayout& lay = arrays_[i];
    const uint64_t span_words =
        static_cast<uint64_t>(lay.elem_word_count) * static_cast<uint64_t>(lay.elem_count);
    if (lay.elem_word_count == 0u || lay.word_offset > total_arr_words ||
        span_words > total_arr_words - lay.word_offset || lay.word_offset < prev_arr_end) {
      return std::unexpected(
          Error::Make(ErrorCode::kInternal,
                      fmt::format("StateBuffer layout certificate violation on ArrayId({})", i)));
    }
    prev_arr_end = lay.word_offset + span_words;
  }

  return DesignLayoutCertificate{
      .signal_count = static_cast<uint32_t>(signals_.size()),
      .array_count = static_cast<uint32_t>(arrays_.size()),
      .total_signal_words = total_sig_words,
      .total_array_words = total_arr_words,
      .valid = true,
  };
}

void StateBuffer::CopySignalPlanesFrom(const StateBuffer& src) {
  if (this == &src) {
    return;
  }
  if (signals_.size() != src.signals_.size() || val_words_.size() != src.val_words_.size()) {
    signals_ = src.signals_;
    val_words_ = src.val_words_;
    xz_words_ = src.xz_words_;
    force_mask_ = src.force_mask_;
    force_val_ = src.force_val_;
    force_xz_ = src.force_xz_;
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
    if (active_force_words_ != 0u || src.active_force_words_ != 0u) {
      std::memcpy(force_mask_.data(), src.force_mask_.data(), bytes);
      std::memcpy(force_val_.data(), src.force_val_.data(), bytes);
      std::memcpy(force_xz_.data(), src.force_xz_.data(), bytes);
    }
  }
  active_force_words_ = src.active_force_words_;
  if (dirty_tracking_enabled_) {
    dirty_sigs_overflow_ = true;
  }
}

void StateBuffer::CopyAllPlanesFrom(const StateBuffer& src) {
  if (this == &src) {
    return;
  }
  CopySignalPlanesFrom(src);
  if (arrays_.size() != src.arrays_.size() ||
      array_val_words_.size() != src.array_val_words_.size()) {
    arrays_ = src.arrays_;
    array_val_words_ = src.array_val_words_;
    array_xz_words_ = src.array_xz_words_;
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
  if (dirty_tracking_enabled_) {
    dirty_arrays_overflow_ = true;
  }
}

}  // namespace svpp
