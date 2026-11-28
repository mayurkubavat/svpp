#include "svpp/base/state_buffer.hpp"

#include <fmt/format.h>

namespace svpp {

SignalId StateBuffer::AddSignal(uint32_t width, bool is_signed, bool four_state,
                                const Logic4& init) {
  const uint32_t w = width == 0 ? 1u : width;
  const auto wc = static_cast<uint32_t>(WordCount(w));
  const auto offset = static_cast<uint32_t>(val_words_.size());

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
  return id;
}

ArrayId StateBuffer::AddArray(uint32_t elem_width, uint32_t elem_count, bool is_signed,
                              bool four_state, const Logic4& elem_init) {
  const uint32_t w = elem_width == 0 ? 1u : elem_width;
  const auto ewc = static_cast<uint32_t>(WordCount(w));
  const auto offset = static_cast<uint32_t>(array_val_words_.size());

  Logic4 sized = elem_init.Resize(w, is_signed);
  if (!four_state) {
    sized = sized.ToTwoState();
  }

  const size_t total_words = static_cast<size_t>(ewc) * static_cast<size_t>(elem_count);
  array_val_words_.reserve(array_val_words_.size() + total_words);
  array_xz_words_.reserve(array_xz_words_.size() + total_words);
  for (uint32_t elem = 0; elem < elem_count; ++elem) {
    array_val_words_.insert(array_val_words_.end(), sized.ValWords().begin(),
                            sized.ValWords().end());
    array_xz_words_.insert(array_xz_words_.end(), sized.XzWords().begin(), sized.XzWords().end());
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
  return id;
}

Result<Logic4> StateBuffer::ReadEffective(SignalId id) const {
  if (!id.IsValid() || id.Index() >= signals_.size()) {
    return std::unexpected(
        Error::Make(ErrorCode::kSignalNotFound, fmt::format("invalid SignalId({})", id.raw)));
  }
  const SignalLayout& lay = signals_[id.Index()];
  std::vector<uint32_t> v(lay.word_count);
  std::vector<uint32_t> x(lay.word_count);
  for (uint32_t i = 0; i < lay.word_count; ++i) {
    const size_t idx = static_cast<size_t>(lay.word_offset) + i;
    const uint32_t fm = force_mask_[idx];
    v[i] = (val_words_[idx] & ~fm) | (force_val_[idx] & fm);
    x[i] = (xz_words_[idx] & ~fm) | (force_xz_[idx] & fm);
  }
  return Logic4::FromPlanes(lay.width, lay.is_signed, std::move(v), std::move(x));
}

Result<Logic4> StateBuffer::ReadDriven(SignalId id) const {
  if (!id.IsValid() || id.Index() >= signals_.size()) {
    return std::unexpected(
        Error::Make(ErrorCode::kSignalNotFound, fmt::format("invalid SignalId({})", id.raw)));
  }
  const SignalLayout& lay = signals_[id.Index()];
  std::vector<uint32_t> v(lay.word_count);
  std::vector<uint32_t> x(lay.word_count);
  for (uint32_t i = 0; i < lay.word_count; ++i) {
    const size_t idx = static_cast<size_t>(lay.word_offset) + i;
    v[i] = val_words_[idx];
    x[i] = xz_words_[idx];
  }
  return Logic4::FromPlanes(lay.width, lay.is_signed, std::move(v), std::move(x));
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
  Logic4 sized = value.Resize(lay.width, lay.is_signed);
  if (!lay.four_state) {
    sized = sized.ToTwoState();
  }
  bool changed = false;
  const auto new_v = sized.ValWords();
  const auto new_x = sized.XzWords();
  for (uint32_t i = 0; i < lay.word_count; ++i) {
    const size_t idx = static_cast<size_t>(lay.word_offset) + i;
    const uint32_t fm = force_mask_[idx];
    const uint32_t old_eff_v = (val_words_[idx] & ~fm) | (force_val_[idx] & fm);
    const uint32_t old_eff_x = (xz_words_[idx] & ~fm) | (force_xz_[idx] & fm);
    val_words_[idx] = new_v[i];
    xz_words_[idx] = new_x[i];
    const uint32_t new_eff_v = (val_words_[idx] & ~fm) | (force_val_[idx] & fm);
    const uint32_t new_eff_x = (xz_words_[idx] & ~fm) | (force_xz_[idx] & fm);
    if (old_eff_v != new_eff_v || old_eff_x != new_eff_x) {
      changed = true;
    }
  }
  return changed;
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
    force_mask_[idx] = word_mask;
    force_val_[idx] = new_v[i];
    force_xz_[idx] = new_x[i];

    const uint32_t new_eff_v = (val_words_[idx] & ~word_mask) | (force_val_[idx] & word_mask);
    const uint32_t new_eff_x = (xz_words_[idx] & ~word_mask) | (force_xz_[idx] & word_mask);
    if (old_eff_v != new_eff_v || old_eff_x != new_eff_x) {
      changed = true;
    }
  }
  return changed;
}

Result<bool> StateBuffer::Release(SignalId id) {
  if (!id.IsValid() || id.Index() >= signals_.size()) {
    return std::unexpected(
        Error::Make(ErrorCode::kSignalNotFound, fmt::format("invalid SignalId({})", id.raw)));
  }
  const SignalLayout& lay = signals_[id.Index()];
  bool changed = false;
  for (uint32_t i = 0; i < lay.word_count; ++i) {
    const size_t idx = static_cast<size_t>(lay.word_offset) + i;
    const uint32_t old_fm = force_mask_[idx];
    if (old_fm == 0u) {
      continue;
    }
    const uint32_t old_eff_v = (val_words_[idx] & ~old_fm) | (force_val_[idx] & old_fm);
    const uint32_t old_eff_x = (xz_words_[idx] & ~old_fm) | (force_xz_[idx] & old_fm);
    force_mask_[idx] = 0u;
    force_val_[idx] = 0u;
    force_xz_[idx] = 0u;
    if (old_eff_v != val_words_[idx] || old_eff_x != xz_words_[idx]) {
      changed = true;
    }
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
  std::vector<uint32_t> v(lay.elem_word_count);
  std::vector<uint32_t> x(lay.elem_word_count);
  for (uint32_t i = 0; i < lay.elem_word_count; ++i) {
    v[i] = array_val_words_[base + i];
    x[i] = array_xz_words_[base + i];
  }
  return Logic4::FromPlanes(lay.elem_width, lay.is_signed, std::move(v), std::move(x));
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
  return changed;
}

}  // namespace svpp
