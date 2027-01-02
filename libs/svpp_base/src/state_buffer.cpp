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

namespace {

[[nodiscard]] Logic4 BuildEffectiveLogic4(const SignalLayout& lay, const uint32_t* val_w,
                                          const uint32_t* xz_w, const uint32_t* fm_w,
                                          const uint32_t* fv_w, const uint32_t* fx_w,
                                          bool has_forces) {
  if (!has_forces) {
    return Logic4::FromPlanesSpan(lay.width, lay.is_signed, {val_w, lay.word_count},
                                  {xz_w, lay.word_count});
  }
  auto blend = [&](uint32_t* dst_v, uint32_t* dst_x) noexcept {
    for (uint32_t i = 0u; i < lay.word_count; ++i) {
      const uint32_t fm = fm_w[i];
      dst_v[i] = (val_w[i] & ~fm) | (fv_w[i] & fm);
      dst_x[i] = (xz_w[i] & ~fm) | (fx_w[i] & fm);
    }
  };
  constexpr uint32_t kStackWords = 64u;
  if (lay.word_count <= kStackWords) {
    std::array<uint32_t, kStackWords> v{};
    std::array<uint32_t, kStackWords> x{};
    blend(v.data(), x.data());
    return Logic4::FromPlanesSpan(lay.width, lay.is_signed, {v.data(), lay.word_count},
                                  {x.data(), lay.word_count});
  }
  std::vector<uint32_t> v(lay.word_count);
  std::vector<uint32_t> x(lay.word_count);
  blend(v.data(), x.data());
  return Logic4::FromPlanes(lay.width, lay.is_signed, std::move(v), std::move(x));
}

}  // namespace

void StateBuffer::ReserveSignals(size_t signal_count, size_t total_words) {
  signals_.reserve(signal_count);
  val_words_.reserve(total_words);
  xz_words_.reserve(total_words);
}

void StateBuffer::ReserveArrays(size_t array_count, size_t total_words) {
  arrays_.reserve(array_count);
  array_init_vals_.reserve(array_count);
  // Cap eager pre-reservation so large lazily-backed memories do not fault backing pages upfront.
  constexpr size_t kMaxEagerArrayReserveWords = 65536u;
  const size_t eager_words = std::min<size_t>(total_words, kMaxEagerArrayReserveWords);
  array_val_words_.reserve(eager_words);
  array_xz_words_.reserve(eager_words);
}

void StateBuffer::EnsureForcePlanesAllocated() {
  if (force_mask_.size() < val_words_.size()) {
    force_mask_.resize(val_words_.size(), 0u);
    force_val_.resize(val_words_.size(), 0u);
    force_xz_.resize(val_words_.size(), 0u);
  }
  signal_forced_valid_ = false;
}

void StateBuffer::EnsureForcePlanesAndBitmapAllocated() {
  if (force_mask_.size() < val_words_.size()) {
    force_mask_.resize(val_words_.size(), 0u);
    force_val_.resize(val_words_.size(), 0u);
    force_xz_.resize(val_words_.size(), 0u);
  }
  const size_t need_words = (signals_.size() + 63u) / 64u;
  if (active_force_words_ == 0u) {
    signal_forced_bits_.assign(need_words, 0ULL);
    forced_signal_count_ = 0u;
    signal_forced_sig_count_ = signals_.size();
    signal_forced_word_count_ = val_words_.size();
    signal_forced_valid_ = true;
  } else if (!IsForceBitmapValid()) {
    RebuildForceBitmapFromPlanes();
  } else if (signal_forced_bits_.size() < need_words) {
    signal_forced_bits_.resize(need_words, 0ULL);
  }
}

void StateBuffer::RebuildForceBitmapFromPlanes() {
  signal_forced_bits_.assign((signals_.size() + 63u) / 64u, 0ULL);
  forced_signal_count_ = 0u;
  if (active_force_words_ != 0u && !force_mask_.empty()) {
    for (size_t i = 0u; i < signals_.size(); ++i) {
      const SignalLayout& lay = signals_[i];
      for (uint32_t w = 0u; w < lay.word_count; ++w) {
        if (force_mask_[static_cast<size_t>(lay.word_offset) + w] != 0u) {
          signal_forced_bits_[i >> 6u] |= (1ULL << (i & 63u));
          ++forced_signal_count_;
          break;
        }
      }
    }
  }
  signal_forced_sig_count_ = signals_.size();
  signal_forced_word_count_ = val_words_.size();
  signal_forced_valid_ = true;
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
  if (!force_mask_.empty()) {
    force_mask_.resize(val_words_.size(), 0u);
    force_val_.resize(val_words_.size(), 0u);
    force_xz_.resize(val_words_.size(), 0u);
  }

  const SignalId id(static_cast<uint32_t>(signals_.size()));
  signals_.push_back(SignalLayout{
      .word_offset = offset,
      .word_count = wc,
      .width = w,
      .is_signed = is_signed,
      .four_state = four_state,
  });
  if (signal_forced_valid_ && signal_forced_sig_count_ + 1u == signals_.size() &&
      signal_forced_word_count_ + wc == val_words_.size()) {
    signal_forced_sig_count_ = signals_.size();
    signal_forced_word_count_ = val_words_.size();
    if (!signal_forced_bits_.empty()) {
      const size_t need_words = (signals_.size() + 63u) / 64u;
      if (signal_forced_bits_.size() < need_words) {
        signal_forced_bits_.resize(need_words, 0ULL);
      }
    }
  }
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
  if (logical_array_words_ > max_words || total_words_u64 > max_words - logical_array_words_ ||
      total_words_u64 > max_words - cur_words) {
    return ArrayId::Invalid();
  }

  Logic4 sized = elem_init.Resize(w, is_signed);
  if (!four_state) {
    sized = sized.ToTwoState();
  }

  const bool defer_storage = (total_words_u64 >= kLazyArrayThresholdWords);
  uint64_t offset = ArrayLayout::kUnallocatedOffset;
  if (!defer_storage) {
    const auto total_words = static_cast<size_t>(total_words_u64);
    const size_t old_size = array_val_words_.size();
    offset = static_cast<uint64_t>(old_size);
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
  }

  const ArrayId id(static_cast<uint32_t>(arrays_.size()));
  const ArrayLayout lay{
      .word_offset = offset,
      .elem_word_count = ewc,
      .elem_width = w,
      .elem_count = elem_count,
      .is_signed = is_signed,
      .four_state = four_state,
      .storage_allocated = !defer_storage,
  };
  arrays_.push_back(lay);
  array_init_vals_.push_back(std::move(sized));
  logical_array_words_ += total_words_u64;
  array_layout_sig_ ^= HashArrayLayoutEntry(id.Index(), lay, array_init_vals_.back());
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
  if (!IsSignalForcedFast(id)) {
    return ReadDriven(id);
  }
  const SignalLayout& lay = signals_[id.Index()];
  if (lay.word_count == 1u) {
    const size_t idx = lay.word_offset;
    const uint32_t fm = force_mask_[idx];
    const uint32_t v = (val_words_[idx] & ~fm) | (force_val_[idx] & fm);
    const uint32_t x = (xz_words_[idx] & ~fm) | (force_xz_[idx] & fm);
    return Logic4::FromWordPair(lay.width, lay.is_signed, v, x);
  }
  const size_t off = static_cast<size_t>(lay.word_offset);
  return BuildEffectiveLogic4(lay, val_words_.data() + off, xz_words_.data() + off,
                              force_mask_.data() + off, force_val_.data() + off,
                              force_xz_.data() + off, true);
}

Bit4 StateBuffer::ReadEffectiveBit(SignalId id, int64_t bit_idx) const noexcept {
  if (!id.IsValid() || id.Index() >= signals_.size()) return Bit4::kX;
  const SignalLayout& lay = signals_[id.Index()];
  if (bit_idx < 0 || std::cmp_greater_equal(bit_idx, lay.width)) return Bit4::kX;
  const auto ub = static_cast<uint32_t>(bit_idx);
  const size_t idx = static_cast<size_t>(lay.word_offset) + (ub / 32u);
  const uint32_t bi = ub % 32u;
  uint32_t eff_v = val_words_[idx], eff_x = xz_words_[idx];
  if (IsSignalForcedFast(id)) {
    const uint32_t fm = force_mask_[idx];
    eff_v = (eff_v & ~fm) | (force_val_[idx] & fm);
    eff_x = (eff_x & ~fm) | (force_xz_[idx] & fm);
  }
  const bool v = ((eff_v >> bi) & 1u) != 0u;
  const bool x = ((eff_x >> bi) & 1u) != 0u;
  return !x ? (v ? Bit4::kOne : Bit4::kZero) : (v ? Bit4::kZ : Bit4::kX);
}

Result<Logic4> StateBuffer::ReadDriven(SignalId id) const {
  if (!id.IsValid() || id.Index() >= signals_.size()) {
    return std::unexpected(
        Error::Make(ErrorCode::kSignalNotFound, fmt::format("invalid SignalId({})", id.raw)));
  }
  const SignalLayout& lay = signals_[id.Index()];
  const size_t off = static_cast<size_t>(lay.word_offset);
  if (lay.word_count == 1u) {
    return Logic4::FromWordPair(lay.width, lay.is_signed, val_words_[off], xz_words_[off]);
  }
  return Logic4::FromPlanesSpan(lay.width, lay.is_signed, {val_words_.data() + off, lay.word_count},
                                {xz_words_.data() + off, lay.word_count});
}

bool StateBuffer::HasUnknown(SignalId id) const noexcept {
  if (!id.IsValid() || id.Index() >= signals_.size()) return false;
  const SignalLayout& lay = signals_[id.Index()];
  const bool forced = IsSignalForcedFast(id);
  for (uint32_t i = 0u; i < lay.word_count; ++i) {
    const size_t idx = static_cast<size_t>(lay.word_offset) + i;
    const uint32_t eff_xz = forced ? ((xz_words_[idx] & ~force_mask_[idx]) |
                                      (force_xz_[idx] & force_mask_[idx]))
                                   : xz_words_[idx];
    if (eff_xz != 0u) return true;
  }
  return false;
}

bool StateBuffer::IsForced(SignalId id) const noexcept {
  if (active_force_words_ == 0u || force_mask_.empty() || !id.IsValid() ||
      id.Index() >= signals_.size()) {
    return false;
  }
  if (IsForceBitmapValid()) [[likely]] return IsSignalForcedBit(id.Index());
  const SignalLayout& lay = signals_[id.Index()];
  for (uint32_t i = 0u; i < lay.word_count; ++i) {
    if (force_mask_[static_cast<size_t>(lay.word_offset) + i] != 0u) return true;
  }
  return false;
}

size_t StateBuffer::ForcedSignalCount() const noexcept {
  if (active_force_words_ == 0u || force_mask_.empty()) return 0u;
  if (IsForceBitmapValid()) [[likely]] return forced_signal_count_;
  size_t count = 0u;
  for (uint32_t i = 0u; i < signals_.size(); ++i) {
    if (IsForced(SignalId(i))) ++count;
  }
  return count;
}

Result<bool> StateBuffer::Deposit(SignalId id, const Logic4& value) {
  if (!id.IsValid() || id.Index() >= signals_.size()) {
    return std::unexpected(
        Error::Make(ErrorCode::kSignalNotFound, fmt::format("invalid SignalId({})", id.raw)));
  }
  const SignalLayout& lay = signals_[id.Index()];
  const bool exact = (value.Width() == lay.width && (lay.four_state || value.IsKnown()));
  Logic4 tmp;
  const Logic4* src = &value;
  if (!exact) {
    tmp = value.Resize(lay.width, lay.is_signed);
    if (!lay.four_state) tmp = tmp.ToTwoState();
    src = &tmp;
  }
  const auto new_v = src->ValWords();
  const auto new_x = src->XzWords();
  const bool has_forces = IsSignalForcedFast(id);
  bool changed = false;
  bool driven_mutated = false;
  for (uint32_t i = 0u; i < lay.word_count; ++i) {
    const size_t idx = static_cast<size_t>(lay.word_offset) + i;
    const uint32_t diff = (val_words_[idx] ^ new_v[i]) | (xz_words_[idx] ^ new_x[i]);
    if (diff != 0u) {
      driven_mutated = true;
      val_words_[idx] = new_v[i];
      xz_words_[idx] = new_x[i];
      const uint32_t unmask = has_forces ? ~force_mask_[idx] : 0xFFFF'FFFFu;
      if ((diff & unmask) != 0u) changed = true;
    }
  }
  if (dirty_tracking_enabled_ && driven_mutated) MarkSignalDirty(id);
  return changed;
}

Result<bool> StateBuffer::DepositWithChange(SignalId id, const Logic4& value, Logic4& prev_eff,
                                            Logic4& new_eff) {
  if (!id.IsValid() || id.Index() >= signals_.size()) {
    return std::unexpected(
        Error::Make(ErrorCode::kSignalNotFound, fmt::format("invalid SignalId({})", id.raw)));
  }
  const SignalLayout& lay = signals_[id.Index()];
  if (lay.word_count == 1u) {
    const bool exact = (value.Width() == lay.width && (lay.four_state || value.IsKnown()));
    Logic4 tmp;
    const Logic4* src = &value;
    if (!exact) {
      tmp = value.Resize(lay.width, lay.is_signed);
      if (!lay.four_state) tmp = tmp.ToTwoState();
      src = &tmp;
    }
    const uint32_t nv0 = src->ValWords()[0];
    const uint32_t nx0 = src->XzWords()[0];
    const size_t idx = static_cast<size_t>(lay.word_offset);
    const uint32_t prev_v = val_words_[idx];
    const uint32_t prev_x = xz_words_[idx];
    if (prev_v == nv0 && prev_x == nx0) return false;
    val_words_[idx] = nv0;
    xz_words_[idx] = nx0;
    if (dirty_tracking_enabled_) MarkSignalDirty(id);
    if (!IsSignalForcedFast(id)) {
      prev_eff = Logic4::FromWordPair(lay.width, lay.is_signed, prev_v, prev_x);
      new_eff = Logic4::FromWordPair(lay.width, lay.is_signed, nv0, nx0);
      return true;
    }
    const uint32_t fm = force_mask_[idx];
    const uint32_t old_v = (prev_v & ~fm) | (force_val_[idx] & fm);
    const uint32_t old_x = (prev_x & ~fm) | (force_xz_[idx] & fm);
    const uint32_t cur_v = (nv0 & ~fm) | (force_val_[idx] & fm);
    const uint32_t cur_x = (nx0 & ~fm) | (force_xz_[idx] & fm);
    if (old_v == cur_v && old_x == cur_x) return false;
    prev_eff = Logic4::FromWordPair(lay.width, lay.is_signed, old_v, old_x);
    new_eff = Logic4::FromWordPair(lay.width, lay.is_signed, cur_v, cur_x);
    return true;
  }
  return DepositSliceWithChange(id, 0u, lay.width, value, prev_eff, new_eff);
}

Result<bool> StateBuffer::DepositSliceWithChange(SignalId id, uint32_t slice_lsb,
                                                 uint32_t slice_width, const Logic4& slice_val,
                                                 Logic4& prev_eff, Logic4& new_eff) {
  if (!id.IsValid() || id.Index() >= signals_.size()) {
    return std::unexpected(
        Error::Make(ErrorCode::kSignalNotFound, fmt::format("invalid SignalId({})", id.raw)));
  }
  const SignalLayout& lay = signals_[id.Index()];
  if (slice_width == 0u || slice_lsb >= lay.width) return false;
  const uint32_t eff_w = std::min(slice_width, lay.width - slice_lsb);
  const bool full_width = (slice_lsb == 0u && eff_w == lay.width);
  const bool target_signed = full_width && lay.is_signed;
  const bool exact = (slice_val.Width() == eff_w && (!full_width || slice_val.IsSigned() == target_signed) &&
                      (lay.four_state || slice_val.IsKnown()));
  Logic4 tmp;
  const Logic4* src = &slice_val;
  if (!exact) {
    tmp = slice_val.Resize(eff_w, target_signed);
    if (!lay.four_state) tmp = tmp.ToTwoState();
    src = &tmp;
  }
  const auto new_v = src->ValWords();
  const auto new_x = src->XzWords();
  const bool has_forces = IsSignalForcedFast(id);
  const size_t off = static_cast<size_t>(lay.word_offset);
  const uint32_t first_w = slice_lsb / 32u;
  const uint32_t last_w = (slice_lsb + eff_w - 1u) / 32u;
  const uint32_t bit_shift = slice_lsb % 32u;
  const uint32_t top_mask = TopWordMask(lay.width);
  struct SliceWord {
    uint32_t wm;
    uint32_t sv;
    uint32_t sx;
  };
  auto get_word = [&](uint32_t wi) noexcept -> SliceWord {
    if (full_width) return {0xFFFF'FFFFu, new_v[wi], new_x[wi]};
    const uint32_t lo = (wi == first_w) ? bit_shift : 0u;
    const uint32_t hi = (wi == last_w) ? (((slice_lsb + eff_w - 1u) % 32u) + 1u) : 32u;
    uint32_t wm = ((hi == 32u) ? 0xFFFF'FFFFu : ((1u << hi) - 1u)) &
                  ~((lo == 0u) ? 0u : ((1u << lo) - 1u));
    if (wi + 1u == lay.word_count) wm &= top_mask;
    const uint32_t rw = wi - first_w;
    if (bit_shift == 0u) return {wm, new_v[rw], new_x[rw]};
    const uint32_t rsh = 32u - bit_shift;
    const uint32_t sv = ((rw > 0u) ? (new_v[rw - 1u] >> rsh) : 0u) |
                        ((rw < new_v.size()) ? (new_v[rw] << bit_shift) : 0u);
    const uint32_t sx = ((rw > 0u) ? (new_x[rw - 1u] >> rsh) : 0u) |
                        ((rw < new_x.size()) ? (new_x[rw] << bit_shift) : 0u);
    return {wm, sv, sx};
  };
  bool eff_changed = false;
  bool driven_mutated = false;
  for (uint32_t wi = first_w; wi <= last_w; ++wi) {
    const SliceWord sw = get_word(wi);
    const size_t idx = off + wi;
    const uint32_t diff = ((val_words_[idx] ^ sw.sv) | (xz_words_[idx] ^ sw.sx)) & sw.wm;
    if (diff != 0u) {
      driven_mutated = true;
      const uint32_t unmask = has_forces ? ~force_mask_[idx] : 0xFFFF'FFFFu;
      if ((diff & unmask) != 0u) eff_changed = true;
    }
  }
  if (!driven_mutated) return false;
  const uint32_t* fm_p = has_forces ? (force_mask_.data() + off) : nullptr;
  const uint32_t* fv_p = has_forces ? (force_val_.data() + off) : nullptr;
  const uint32_t* fx_p = has_forces ? (force_xz_.data() + off) : nullptr;
  Logic4 prev_tmp;
  if (eff_changed) {
    prev_tmp = BuildEffectiveLogic4(lay, val_words_.data() + off, xz_words_.data() + off, fm_p,
                                    fv_p, fx_p, has_forces);
  }
  for (uint32_t wi = first_w; wi <= last_w; ++wi) {
    const SliceWord sw = get_word(wi);
    const size_t idx = off + wi;
    const uint32_t nv = (val_words_[idx] & ~sw.wm) | (sw.sv & sw.wm);
    const uint32_t nx = (xz_words_[idx] & ~sw.wm) | (sw.sx & sw.wm);
    if (val_words_[idx] != nv || xz_words_[idx] != nx) {
      val_words_[idx] = nv;
      xz_words_[idx] = nx;
    }
  }
  if (dirty_tracking_enabled_) MarkSignalDirty(id);
  if (!eff_changed) return false;
  new_eff = (!has_forces && full_width)
                ? (exact ? slice_val : std::move(tmp))
                : BuildEffectiveLogic4(lay, val_words_.data() + off, xz_words_.data() + off, fm_p,
                                       fv_p, fx_p, has_forces);
  prev_eff = std::move(prev_tmp);
  return true;
}

Result<bool> StateBuffer::Force(SignalId id, const Logic4& value) {
  if (!id.IsValid() || id.Index() >= signals_.size()) {
    return std::unexpected(
        Error::Make(ErrorCode::kSignalNotFound, fmt::format("invalid SignalId({})", id.raw)));
  }
  const SignalLayout& lay = signals_[id.Index()];
  EnsureForcePlanesAndBitmapAllocated();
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
  UpdateSignalForceBit(id, true);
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
  EnsureForcePlanesAndBitmapAllocated();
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
  UpdateSignalForceBit(id, true);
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
  if (!IsSignalForcedFast(id)) {
    return false;
  }
  if (!IsForceBitmapValid()) {
    RebuildForceBitmapFromPlanes();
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
  if (any_released) {
    UpdateSignalForceBit(id, false);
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
  if (width == 0u || lsb >= lay.width || !IsSignalForcedFast(id)) {
    return false;
  }
  if (!IsForceBitmapValid()) {
    RebuildForceBitmapFromPlanes();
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
  if (any_released) {
    bool still_forced = false;
    for (uint32_t i = 0u; i < lay.word_count && !still_forced; ++i)
      still_forced = (force_mask_[static_cast<size_t>(lay.word_offset) + i] != 0u);
    UpdateSignalForceBit(id, still_forced);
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
  if (!array_forces_.empty()) [[unlikely]] {
    if (const auto fit = array_forces_.find(MakeArrayForceKey(id, flat_index));
        fit != array_forces_.end()) {
      return fit->second;
    }
  }
  return ReadArrayElemDriven(id, flat_index);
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
  const bool exact = (value.Width() == lay.elem_width && (lay.four_state || value.IsKnown()));
  Logic4 sized;
  const Logic4* src = &value;
  if (!exact) {
    sized = value.Resize(lay.elem_width, lay.is_signed);
    if (!lay.four_state) sized = sized.ToTwoState();
    src = &sized;
  }
  const auto new_v = src->ValWords();
  const auto new_x = src->XzWords();
  if (!lay.storage_allocated) {
    const auto init_v = array_init_vals_[id.Index()].ValWords();
    const auto init_x = array_init_vals_[id.Index()].XzWords();
    bool matches_init = true;
    for (uint32_t i = 0; i < lay.elem_word_count; ++i) {
      if (init_v[i] != new_v[i] || init_x[i] != new_x[i]) {
        matches_init = false;
        break;
      }
    }
    if (matches_init) {
      return false;
    }
    SVPP_RETURN_IF_ERROR(EnsureArrayAllocated(id.Index()));
  }
  const ArrayLayout& live_lay = arrays_[id.Index()];
  const size_t base =
      static_cast<size_t>(live_lay.word_offset) +
      static_cast<size_t>(flat_index) * static_cast<size_t>(live_lay.elem_word_count);
  bool changed = false;
  for (uint32_t i = 0; i < live_lay.elem_word_count; ++i) {
    if (array_val_words_[base + i] != new_v[i] || array_xz_words_[base + i] != new_x[i]) {
      array_val_words_[base + i] = new_v[i];
      array_xz_words_[base + i] = new_x[i];
      changed = true;
    }
  }
  if (dirty_tracking_enabled_ && changed) {
    MarkArrayElemDirty(id, flat_index);
  }
  if (IsArrayElemForced(id, flat_index)) [[unlikely]] {
    return false;
  }
  return changed;
}

}  // namespace svpp
