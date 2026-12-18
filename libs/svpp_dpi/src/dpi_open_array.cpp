// =============================================================================
// libs/svpp_dpi/src/dpi_open_array.cpp — IEEE 1800-2023 §35.5.6.1 Open Arrays
// =============================================================================

#include <algorithm>
#include <cstdarg>
#include <cstddef>
#include <cstdint>
#include <cstring>

#include "dpi_internal.hpp"

namespace svpp::dpi::detail {

void* OpenArrayBox::DataPtr() noexcept {
  switch (elem_dpi_type) {
    case ir::DpiTypeKind::kLogicVec:
      return buf_logic_vec.empty() ? nullptr : static_cast<void*>(buf_logic_vec.data());
    case ir::DpiTypeKind::kBitVec:
      return buf_bit_vec.empty() ? nullptr : static_cast<void*>(buf_bit_vec.data());
    case ir::DpiTypeKind::kLogicScalar:
      return buf_logic_scalar.empty() ? nullptr : static_cast<void*>(buf_logic_scalar.data());
    case ir::DpiTypeKind::kBitScalar:
      return buf_bit_scalar.empty() ? nullptr : static_cast<void*>(buf_bit_scalar.data());
    case ir::DpiTypeKind::kInt64:
    case ir::DpiTypeKind::kChandle:
      return buf_i64.empty() ? nullptr : static_cast<void*>(buf_i64.data());
    case ir::DpiTypeKind::kReal:
      return buf_real.empty() ? nullptr : static_cast<void*>(buf_real.data());
    case ir::DpiTypeKind::kShortReal:
      return buf_shortreal.empty() ? nullptr : static_cast<void*>(buf_shortreal.data());
    case ir::DpiTypeKind::kUint32:
      return buf_u32.empty() ? nullptr : static_cast<void*>(buf_u32.data());
    case ir::DpiTypeKind::kVoid:
    case ir::DpiTypeKind::kString:
    case ir::DpiTypeKind::kInt32:
      return buf_i32.empty() ? nullptr : static_cast<void*>(buf_i32.data());
  }
  return nullptr;
}

const void* OpenArrayBox::DataPtr() const noexcept {
  return const_cast<OpenArrayBox*>(this)->DataPtr();
}

void MarshalOpenArrayToBox(const sim::DpiOpenArrayData& src, OpenArrayBox& box) {
  box.dims = src.dims;
  box.elem_width = std::max<uint32_t>(1u, src.elem_width);
  box.elem_signed = src.elem_signed;
  box.elem_four_state = src.elem_four_state;
  box.elem_dpi_type = src.elem_dpi_type;
  box.total_elems = src.elements.size();

  if (box.dims.empty()) {
    box.dims.push_back(ir::ArrayDimInfo{
        .left = 0,
        .right = (box.total_elems > 0u) ? static_cast<int32_t>(box.total_elems - 1u) : -1,
        .count = static_cast<uint32_t>(box.total_elems),
    });
  }

  switch (box.elem_dpi_type) {
    case ir::DpiTypeKind::kLogicVec: {
      const size_t wpe = box.WordsPerElem();
      box.elem_stride_bytes = wpe * sizeof(svLogicVecVal);
      box.buf_logic_vec.assign(box.total_elems * wpe, svLogicVecVal{.aval = 0u, .bval = 0u});
      for (size_t i = 0; i < box.total_elems; ++i) {
        const auto vec =
            Logic4ToSvLogicVec(src.elements[i].Resize(box.elem_width, box.elem_signed));
        const size_t copy_n = std::min(wpe, vec.size());
        for (size_t w = 0; w < copy_n; ++w) {
          box.buf_logic_vec[i * wpe + w] = vec[w];
        }
      }
      break;
    }
    case ir::DpiTypeKind::kBitVec: {
      const size_t wpe = box.WordsPerElem();
      box.elem_stride_bytes = wpe * sizeof(svBitVecVal);
      box.buf_bit_vec.assign(box.total_elems * wpe, 0u);
      for (size_t i = 0; i < box.total_elems; ++i) {
        const auto vec = Logic4ToSvBitVec(src.elements[i].Resize(box.elem_width, box.elem_signed));
        const size_t copy_n = std::min(wpe, vec.size());
        for (size_t w = 0; w < copy_n; ++w) {
          box.buf_bit_vec[i * wpe + w] = vec[w];
        }
      }
      break;
    }
    case ir::DpiTypeKind::kLogicScalar: {
      box.elem_stride_bytes = sizeof(svLogic);
      box.buf_logic_scalar.resize(box.total_elems, sv_x);
      for (size_t i = 0; i < box.total_elems; ++i) {
        const Bit4 b = src.elements[i].Bit(0);
        if (b == Bit4::kZero) {
          box.buf_logic_scalar[i] = sv_0;
        } else if (b == Bit4::kOne) {
          box.buf_logic_scalar[i] = sv_1;
        } else if (b == Bit4::kZ) {
          box.buf_logic_scalar[i] = sv_z;
        } else {
          box.buf_logic_scalar[i] = sv_x;
        }
      }
      break;
    }
    case ir::DpiTypeKind::kBitScalar: {
      box.elem_stride_bytes = sizeof(svBit);
      box.buf_bit_scalar.resize(box.total_elems, 0u);
      for (size_t i = 0; i < box.total_elems; ++i) {
        box.buf_bit_scalar[i] = (src.elements[i].Bit(0) == Bit4::kOne) ? sv_1 : sv_0;
      }
      break;
    }
    case ir::DpiTypeKind::kInt64:
    case ir::DpiTypeKind::kChandle: {
      box.elem_stride_bytes = sizeof(int64_t);
      box.buf_i64.resize(box.total_elems, 0);
      for (size_t i = 0; i < box.total_elems; ++i) {
        box.buf_i64[i] =
            static_cast<int64_t>(src.elements[i].Resize(64, box.elem_signed).ToU64().value_or(0));
      }
      break;
    }
    case ir::DpiTypeKind::kReal: {
      box.elem_stride_bytes = sizeof(double);
      box.buf_real.resize(box.total_elems, 0.0);
      for (size_t i = 0; i < box.total_elems; ++i) {
        const uint64_t raw = src.elements[i].Resize(64, false).ToU64().value_or(0);
        double d = 0.0;
        std::memcpy(&d, &raw, sizeof(double));
        box.buf_real[i] = d;
      }
      break;
    }
    case ir::DpiTypeKind::kShortReal: {
      box.elem_stride_bytes = sizeof(float);
      box.buf_shortreal.resize(box.total_elems, 0.0F);
      for (size_t i = 0; i < box.total_elems; ++i) {
        const uint64_t raw = src.elements[i].Resize(64, false).ToU64().value_or(0);
        double d = 0.0;
        std::memcpy(&d, &raw, sizeof(double));
        box.buf_shortreal[i] = static_cast<float>(d);
      }
      break;
    }
    case ir::DpiTypeKind::kUint32: {
      box.elem_stride_bytes = sizeof(uint32_t);
      box.buf_u32.resize(box.total_elems, 0u);
      for (size_t i = 0; i < box.total_elems; ++i) {
        box.buf_u32[i] = static_cast<uint32_t>(src.elements[i].ToU64().value_or(0));
      }
      break;
    }
    case ir::DpiTypeKind::kVoid:
    case ir::DpiTypeKind::kString:
    case ir::DpiTypeKind::kInt32: {
      box.elem_stride_bytes = sizeof(int32_t);
      box.buf_i32.resize(box.total_elems, 0);
      for (size_t i = 0; i < box.total_elems; ++i) {
        box.buf_i32[i] =
            static_cast<int32_t>(src.elements[i].Resize(32, box.elem_signed).ToU64().value_or(0));
      }
      break;
    }
  }
}

void MarshalBoxToOpenArray(const OpenArrayBox& box, sim::DpiOpenArrayData& dst) {
  dst.elements.resize(box.total_elems);
  switch (box.elem_dpi_type) {
    case ir::DpiTypeKind::kLogicVec: {
      const size_t wpe = box.WordsPerElem();
      for (size_t i = 0; i < box.total_elems; ++i) {
        dst.elements[i] =
            SvLogicVecToLogic4(&box.buf_logic_vec[i * wpe], box.elem_width, box.elem_signed);
      }
      break;
    }
    case ir::DpiTypeKind::kBitVec: {
      const size_t wpe = box.WordsPerElem();
      for (size_t i = 0; i < box.total_elems; ++i) {
        dst.elements[i] =
            SvBitVecToLogic4(&box.buf_bit_vec[i * wpe], box.elem_width, box.elem_signed);
      }
      break;
    }
    case ir::DpiTypeKind::kLogicScalar: {
      for (size_t i = 0; i < box.total_elems; ++i) {
        Logic4 lv(1, false);
        const svLogic s = box.buf_logic_scalar[i];
        lv.SetBit(0, (s == sv_0)   ? Bit4::kZero
                     : (s == sv_1) ? Bit4::kOne
                     : (s == sv_z) ? Bit4::kZ
                                   : Bit4::kX);
        dst.elements[i] = std::move(lv);
      }
      break;
    }
    case ir::DpiTypeKind::kBitScalar: {
      for (size_t i = 0; i < box.total_elems; ++i) {
        dst.elements[i] = Logic4::FromU64(1, (box.buf_bit_scalar[i] & 1u) != 0u ? 1u : 0u, false);
      }
      break;
    }
    case ir::DpiTypeKind::kInt64:
    case ir::DpiTypeKind::kChandle: {
      for (size_t i = 0; i < box.total_elems; ++i) {
        dst.elements[i] = Logic4::FromI64(box.elem_width, box.buf_i64[i], box.elem_signed);
      }
      break;
    }
    case ir::DpiTypeKind::kReal: {
      for (size_t i = 0; i < box.total_elems; ++i) {
        uint64_t raw = 0;
        std::memcpy(&raw, &box.buf_real[i], sizeof(uint64_t));
        dst.elements[i] = Logic4::FromU64(64, raw, false);
      }
      break;
    }
    case ir::DpiTypeKind::kShortReal: {
      for (size_t i = 0; i < box.total_elems; ++i) {
        const auto d = static_cast<double>(box.buf_shortreal[i]);
        uint64_t raw = 0;
        std::memcpy(&raw, &d, sizeof(uint64_t));
        dst.elements[i] = Logic4::FromU64(64, raw, false);
      }
      break;
    }
    case ir::DpiTypeKind::kUint32: {
      for (size_t i = 0; i < box.total_elems; ++i) {
        dst.elements[i] = Logic4::FromU64(box.elem_width, box.buf_u32[i], false);
      }
      break;
    }
    case ir::DpiTypeKind::kVoid:
    case ir::DpiTypeKind::kString:
    case ir::DpiTypeKind::kInt32: {
      for (size_t i = 0; i < box.total_elems; ++i) {
        dst.elements[i] = Logic4::FromI64(box.elem_width, box.buf_i32[i], box.elem_signed);
      }
      break;
    }
  }
}

namespace {

bool NormalizeDimIndex(const ir::ArrayDimInfo& dim, int idx, size_t& out_norm) noexcept {
  if (dim.count == 0u) {
    return false;
  }
  if (dim.left <= dim.right) {
    if (idx < dim.left || idx > dim.right) {
      return false;
    }
    out_norm = static_cast<size_t>(idx - dim.left);
    return true;
  }
  if (idx > dim.left || idx < dim.right) {
    return false;
  }
  out_norm = static_cast<size_t>(dim.left - idx);
  return true;
}

void* ElemPtrAtLinear(OpenArrayBox* box, size_t linear) noexcept {
  if (box == nullptr || linear >= box->total_elems) {
    return nullptr;
  }
  auto* base = static_cast<uint8_t*>(box->DataPtr());
  if (base == nullptr) {
    return nullptr;
  }
  return base + (linear * box->elem_stride_bytes);
}

}  // namespace

void RetainOpenArrayAbiSymbols() noexcept {
  static volatile uintptr_t anchor = 0;
  anchor ^= reinterpret_cast<uintptr_t>(&svGetPartselBit);
  anchor ^= reinterpret_cast<uintptr_t>(&svGetPartselLogic);
  anchor ^= reinterpret_cast<uintptr_t>(&svPutPartselBit);
  anchor ^= reinterpret_cast<uintptr_t>(&svPutPartselLogic);
  anchor ^= reinterpret_cast<uintptr_t>(&svLeft);
  anchor ^= reinterpret_cast<uintptr_t>(&svRight);
  anchor ^= reinterpret_cast<uintptr_t>(&svLow);
  anchor ^= reinterpret_cast<uintptr_t>(&svHigh);
  anchor ^= reinterpret_cast<uintptr_t>(&svIncrement);
  anchor ^= reinterpret_cast<uintptr_t>(&svSize);
  anchor ^= reinterpret_cast<uintptr_t>(&svDimensions);
  anchor ^= reinterpret_cast<uintptr_t>(&svLength);
  anchor ^= reinterpret_cast<uintptr_t>(&svSizeOfArray);
  anchor ^= reinterpret_cast<uintptr_t>(&svGetArrayPtr);
  anchor ^= reinterpret_cast<uintptr_t>(&svGetArrElemPtr);
  anchor ^= reinterpret_cast<uintptr_t>(&svGetArrElemPtr1);
  anchor ^= reinterpret_cast<uintptr_t>(&svGetArrElemPtr2);
  anchor ^= reinterpret_cast<uintptr_t>(&svGetArrElemPtr3);
  anchor ^= reinterpret_cast<uintptr_t>(&svPutBitArrElem1VecVal);
  anchor ^= reinterpret_cast<uintptr_t>(&svGetBitArrElem1VecVal);
  anchor ^= reinterpret_cast<uintptr_t>(&svPutLogicArrElem1VecVal);
  anchor ^= reinterpret_cast<uintptr_t>(&svGetLogicArrElem1VecVal);
  anchor ^= reinterpret_cast<uintptr_t>(&svPutBitArrElem2VecVal);
  anchor ^= reinterpret_cast<uintptr_t>(&svGetBitArrElem2VecVal);
  anchor ^= reinterpret_cast<uintptr_t>(&svPutLogicArrElem2VecVal);
  anchor ^= reinterpret_cast<uintptr_t>(&svGetLogicArrElem2VecVal);
  anchor ^= reinterpret_cast<uintptr_t>(&svPutBitArrElem3VecVal);
  anchor ^= reinterpret_cast<uintptr_t>(&svGetBitArrElem3VecVal);
  anchor ^= reinterpret_cast<uintptr_t>(&svPutLogicArrElem3VecVal);
  anchor ^= reinterpret_cast<uintptr_t>(&svGetLogicArrElem3VecVal);
  anchor ^= reinterpret_cast<uintptr_t>(&svPutLogicArrElemVecVal);
  anchor ^= reinterpret_cast<uintptr_t>(&svGetLogicArrElemVecVal);
}

}  // namespace svpp::dpi::detail

namespace svpp::dpi {

void ScopedOpenArrayHandle::BoxDeleter::operator()(void* p) const noexcept {
  delete static_cast<detail::OpenArrayBox*>(p);
}

ScopedOpenArrayHandle::ScopedOpenArrayHandle(const sim::DpiOpenArrayData& data)
    : box_(new detail::OpenArrayBox()) {
  detail::MarshalOpenArrayToBox(data, *static_cast<detail::OpenArrayBox*>(box_.get()));
}

ScopedOpenArrayHandle::~ScopedOpenArrayHandle() = default;

svOpenArrayHandle ScopedOpenArrayHandle::Handle() const noexcept {
  return box_.get();
}

void ScopedOpenArrayHandle::CopyBackTo(sim::DpiOpenArrayData& dst) const {
  if (box_ != nullptr) {
    detail::MarshalBoxToOpenArray(*static_cast<const detail::OpenArrayBox*>(box_.get()), dst);
  }
}

}  // namespace svpp::dpi

extern "C" {

void svGetPartselBit(svBitVecVal* d, const svBitVecVal* s, int i, int w) {
  if (d == nullptr || s == nullptr || i < 0 || w <= 0) {
    return;
  }
  const int nwords = (w + 31) / 32;
  for (int k = 0; k < nwords; ++k) {
    d[k] = 0u;
  }
  for (int b = 0; b < w; ++b) {
    svPutBitselBit(d, b, svGetBitselBit(s, i + b));
  }
}

void svGetPartselLogic(svLogicVecVal* d, const svLogicVecVal* s, int i, int w) {
  if (d == nullptr || s == nullptr || i < 0 || w <= 0) {
    return;
  }
  const int nwords = (w + 31) / 32;
  for (int k = 0; k < nwords; ++k) {
    d[k].aval = 0u;
    d[k].bval = 0u;
  }
  for (int b = 0; b < w; ++b) {
    svPutBitselLogic(d, b, svGetBitselLogic(s, i + b));
  }
}

void svPutPartselBit(svBitVecVal* d, const svBitVecVal s, int i, int w) {
  if (d == nullptr || i < 0 || w <= 0) {
    return;
  }
  const int lim = std::min(w, 32);
  for (int b = 0; b < lim; ++b) {
    svPutBitselBit(d, i + b, static_cast<svBit>((s >> static_cast<unsigned>(b)) & 1u));
  }
}

void svPutPartselLogic(svLogicVecVal* d, const svLogicVecVal s, int i, int w) {
  if (d == nullptr || i < 0 || w <= 0) {
    return;
  }
  const int lim = std::min(w, 32);
  for (int b = 0; b < lim; ++b) {
    const uint32_t a = (s.aval >> static_cast<unsigned>(b)) & 1u;
    const uint32_t bv = (s.bval >> static_cast<unsigned>(b)) & 1u;
    svPutBitselLogic(d, i + b, static_cast<svLogic>((bv << 1u) | a));
  }
}

int svDimensions(const svOpenArrayHandle h) {
  if (h == nullptr) {
    return 0;
  }
  const auto* box = static_cast<const svpp::dpi::detail::OpenArrayBox*>(h);
  return static_cast<int>(box->dims.size());
}

int svLeft(const svOpenArrayHandle h, int d) {
  if (h == nullptr) {
    return 0;
  }
  const auto* box = static_cast<const svpp::dpi::detail::OpenArrayBox*>(h);
  if (d == 0) {
    return static_cast<int>(box->elem_width) - 1;
  }
  if (d < 1 || static_cast<size_t>(d) > box->dims.size()) {
    return 0;
  }
  return box->dims[static_cast<size_t>(d - 1)].left;
}

int svRight(const svOpenArrayHandle h, int d) {
  if (h == nullptr) {
    return 0;
  }
  const auto* box = static_cast<const svpp::dpi::detail::OpenArrayBox*>(h);
  if (d == 0) {
    return 0;
  }
  if (d < 1 || static_cast<size_t>(d) > box->dims.size()) {
    return 0;
  }
  return box->dims[static_cast<size_t>(d - 1)].right;
}

int svLow(const svOpenArrayHandle h, int d) {
  if (h == nullptr) {
    return 0;
  }
  const auto* box = static_cast<const svpp::dpi::detail::OpenArrayBox*>(h);
  if (d == 0) {
    return 0;
  }
  if (d < 1 || static_cast<size_t>(d) > box->dims.size()) {
    return 0;
  }
  const auto& dim = box->dims[static_cast<size_t>(d - 1)];
  if (dim.count == 0u) {
    return 0;
  }
  return std::min(dim.left, dim.right);
}

int svHigh(const svOpenArrayHandle h, int d) {
  if (h == nullptr) {
    return 0;
  }
  const auto* box = static_cast<const svpp::dpi::detail::OpenArrayBox*>(h);
  if (d == 0) {
    return static_cast<int>(box->elem_width) - 1;
  }
  if (d < 1 || static_cast<size_t>(d) > box->dims.size()) {
    return 0;
  }
  const auto& dim = box->dims[static_cast<size_t>(d - 1)];
  if (dim.count == 0u) {
    return -1;
  }
  return std::max(dim.left, dim.right);
}

int svIncrement(const svOpenArrayHandle h, int d) {
  if (h == nullptr) {
    return 0;
  }
  const auto* box = static_cast<const svpp::dpi::detail::OpenArrayBox*>(h);
  if (d == 0) {
    return 1;
  }
  if (d < 1 || static_cast<size_t>(d) > box->dims.size()) {
    return 0;
  }
  const auto& dim = box->dims[static_cast<size_t>(d - 1)];
  return (dim.left >= dim.right) ? 1 : -1;
}

int svLength(const svOpenArrayHandle h, int d) {
  if (h == nullptr) {
    return 0;
  }
  const auto* box = static_cast<const svpp::dpi::detail::OpenArrayBox*>(h);
  if (d == 0) {
    return static_cast<int>(box->elem_width);
  }
  if (d < 1 || static_cast<size_t>(d) > box->dims.size()) {
    return 0;
  }
  return static_cast<int>(box->dims[static_cast<size_t>(d - 1)].count);
}

int svSize(const svOpenArrayHandle h, int d) {
  return svLength(h, d);
}

int svSizeOfArray(const svOpenArrayHandle h) {
  if (h == nullptr) {
    return 0;
  }
  const auto* box = static_cast<const svpp::dpi::detail::OpenArrayBox*>(h);
  return static_cast<int>(box->total_elems * box->elem_stride_bytes);
}

void* svGetArrayPtr(const svOpenArrayHandle h) {
  if (h == nullptr) {
    return nullptr;
  }
  auto* box = static_cast<svpp::dpi::detail::OpenArrayBox*>(h);
  return box->DataPtr();
}

void* svGetArrElemPtr1(const svOpenArrayHandle h, int indx1) {
  if (h == nullptr) {
    return nullptr;
  }
  auto* box = static_cast<svpp::dpi::detail::OpenArrayBox*>(h);
  if (box->dims.empty()) {
    return nullptr;
  }
  size_t norm = 0;
  if (!svpp::dpi::detail::NormalizeDimIndex(box->dims[0], indx1, norm)) {
    return nullptr;
  }
  return svpp::dpi::detail::ElemPtrAtLinear(box, norm);
}

void* svGetArrElemPtr2(const svOpenArrayHandle h, int indx1, int indx2) {
  if (h == nullptr) {
    return nullptr;
  }
  auto* box = static_cast<svpp::dpi::detail::OpenArrayBox*>(h);
  if (box->dims.size() < 2u) {
    return nullptr;
  }
  size_t n1 = 0;
  size_t n2 = 0;
  if (!svpp::dpi::detail::NormalizeDimIndex(box->dims[0], indx1, n1) ||
      !svpp::dpi::detail::NormalizeDimIndex(box->dims[1], indx2, n2)) {
    return nullptr;
  }
  return svpp::dpi::detail::ElemPtrAtLinear(box, n1 * box->dims[1].count + n2);
}

void* svGetArrElemPtr3(const svOpenArrayHandle h, int indx1, int indx2, int indx3) {
  if (h == nullptr) {
    return nullptr;
  }
  auto* box = static_cast<svpp::dpi::detail::OpenArrayBox*>(h);
  if (box->dims.size() < 3u) {
    return nullptr;
  }
  size_t n1 = 0;
  size_t n2 = 0;
  size_t n3 = 0;
  if (!svpp::dpi::detail::NormalizeDimIndex(box->dims[0], indx1, n1) ||
      !svpp::dpi::detail::NormalizeDimIndex(box->dims[1], indx2, n2) ||
      !svpp::dpi::detail::NormalizeDimIndex(box->dims[2], indx3, n3)) {
    return nullptr;
  }
  const size_t lin = (n1 * box->dims[1].count + n2) * box->dims[2].count + n3;
  return svpp::dpi::detail::ElemPtrAtLinear(box, lin);
}

void* svGetArrElemPtr(const svOpenArrayHandle h, int indx1, ...) {
  if (h == nullptr) {
    return nullptr;
  }
  auto* box = static_cast<svpp::dpi::detail::OpenArrayBox*>(h);
  if (box->dims.empty()) {
    return nullptr;
  }
  size_t lin = 0;
  size_t n0 = 0;
  if (!svpp::dpi::detail::NormalizeDimIndex(box->dims[0], indx1, n0)) {
    return nullptr;
  }
  lin = n0;
  if (box->dims.size() > 1u) {
    va_list ap;
    va_start(ap, indx1);
    for (size_t d = 1; d < box->dims.size(); ++d) {
      const int idx = va_arg(ap, int);
      size_t nd = 0;
      if (!svpp::dpi::detail::NormalizeDimIndex(box->dims[d], idx, nd)) {
        va_end(ap);
        return nullptr;
      }
      lin = lin * box->dims[d].count + nd;
    }
    va_end(ap);
  }
  return svpp::dpi::detail::ElemPtrAtLinear(box, lin);
}

void svPutBitArrElem1VecVal(const svOpenArrayHandle d, const svBitVecVal* s, int indx1) {
  if (d == nullptr || s == nullptr) {
    return;
  }
  auto* box = static_cast<svpp::dpi::detail::OpenArrayBox*>(d);
  void* ptr = svGetArrElemPtr1(d, indx1);
  if (ptr == nullptr) {
    return;
  }
  if (box->elem_dpi_type == svpp::ir::DpiTypeKind::kBitScalar) {
    *static_cast<svBit*>(ptr) = static_cast<svBit>(s[0] & 1u);
    return;
  }
  if (box->elem_dpi_type == svpp::ir::DpiTypeKind::kLogicScalar) {
    *static_cast<svLogic*>(ptr) = ((s[0] & 1u) != 0u) ? sv_1 : sv_0;
    return;
  }
  if (box->elem_dpi_type != svpp::ir::DpiTypeKind::kBitVec &&
      box->elem_dpi_type != svpp::ir::DpiTypeKind::kInt32 &&
      box->elem_dpi_type != svpp::ir::DpiTypeKind::kUint32) {
    return;
  }
  const size_t nbytes = box->WordsPerElem() * sizeof(svBitVecVal);
  if (box->elem_stride_bytes < nbytes) {
    return;
  }
  std::memcpy(ptr, s, nbytes);
}

void svGetBitArrElem1VecVal(svBitVecVal* d, const svOpenArrayHandle s, int indx1) {
  if (d == nullptr || s == nullptr) {
    return;
  }
  const auto* box = static_cast<const svpp::dpi::detail::OpenArrayBox*>(s);
  const void* ptr = svGetArrElemPtr1(s, indx1);
  if (ptr == nullptr) {
    return;
  }
  if (box->elem_dpi_type == svpp::ir::DpiTypeKind::kBitScalar) {
    d[0] = static_cast<svBitVecVal>(*static_cast<const svBit*>(ptr) & 1u);
    return;
  }
  if (box->elem_dpi_type == svpp::ir::DpiTypeKind::kLogicScalar) {
    const svLogic v = *static_cast<const svLogic*>(ptr);
    d[0] = (v == sv_1) ? 1u : 0u;
    return;
  }
  if (box->elem_dpi_type != svpp::ir::DpiTypeKind::kBitVec &&
      box->elem_dpi_type != svpp::ir::DpiTypeKind::kInt32 &&
      box->elem_dpi_type != svpp::ir::DpiTypeKind::kUint32) {
    return;
  }
  const size_t nbytes = box->WordsPerElem() * sizeof(svBitVecVal);
  if (box->elem_stride_bytes < nbytes) {
    return;
  }
  std::memcpy(d, ptr, nbytes);
}

void svPutLogicArrElem1VecVal(const svOpenArrayHandle d, const svLogicVecVal* s, int indx1) {
  if (d == nullptr || s == nullptr) {
    return;
  }
  auto* box = static_cast<svpp::dpi::detail::OpenArrayBox*>(d);
  void* ptr = svGetArrElemPtr1(d, indx1);
  if (ptr == nullptr) {
    return;
  }
  if (box->elem_dpi_type == svpp::ir::DpiTypeKind::kLogicScalar) {
    const uint32_t a = s[0].aval & 1u;
    const uint32_t b = s[0].bval & 1u;
    *static_cast<svLogic*>(ptr) = static_cast<svLogic>((b << 1u) | a);
    return;
  }
  if (box->elem_dpi_type == svpp::ir::DpiTypeKind::kBitScalar) {
    *static_cast<svBit*>(ptr) = ((s[0].bval & 1u) == 0u && (s[0].aval & 1u) != 0u) ? sv_1 : sv_0;
    return;
  }
  if (box->elem_dpi_type != svpp::ir::DpiTypeKind::kLogicVec) {
    return;
  }
  const size_t nbytes = box->WordsPerElem() * sizeof(svLogicVecVal);
  if (box->elem_stride_bytes < nbytes) {
    return;
  }
  std::memcpy(ptr, s, nbytes);
}

void svGetLogicArrElem1VecVal(svLogicVecVal* d, const svOpenArrayHandle s, int indx1) {
  if (d == nullptr || s == nullptr) {
    return;
  }
  const auto* box = static_cast<const svpp::dpi::detail::OpenArrayBox*>(s);
  const void* ptr = svGetArrElemPtr1(s, indx1);
  if (ptr == nullptr) {
    return;
  }
  if (box->elem_dpi_type == svpp::ir::DpiTypeKind::kLogicScalar) {
    const auto v = static_cast<uint32_t>(*static_cast<const svLogic*>(ptr));
    d[0].aval = v & 1u;
    d[0].bval = (v >> 1u) & 1u;
    return;
  }
  if (box->elem_dpi_type == svpp::ir::DpiTypeKind::kBitScalar) {
    d[0].aval = static_cast<uint32_t>(*static_cast<const svBit*>(ptr) & 1u);
    d[0].bval = 0u;
    return;
  }
  if (box->elem_dpi_type != svpp::ir::DpiTypeKind::kLogicVec) {
    return;
  }
  const size_t nbytes = box->WordsPerElem() * sizeof(svLogicVecVal);
  if (box->elem_stride_bytes < nbytes) {
    return;
  }
  std::memcpy(d, ptr, nbytes);
}

static void PutBitVecAtPtr(svpp::dpi::detail::OpenArrayBox* box, void* ptr,
                           const svBitVecVal* s) noexcept {
  if (box == nullptr || ptr == nullptr || s == nullptr) {
    return;
  }
  if (box->elem_dpi_type == svpp::ir::DpiTypeKind::kBitScalar) {
    *static_cast<svBit*>(ptr) = static_cast<svBit>(s[0] & 1u);
    return;
  }
  if (box->elem_dpi_type == svpp::ir::DpiTypeKind::kLogicScalar) {
    *static_cast<svLogic*>(ptr) = ((s[0] & 1u) != 0u) ? sv_1 : sv_0;
    return;
  }
  const size_t nbytes = box->WordsPerElem() * sizeof(svBitVecVal);
  if (box->elem_stride_bytes >= nbytes) {
    std::memcpy(ptr, s, nbytes);
  }
}

static void GetBitVecAtPtr(const svpp::dpi::detail::OpenArrayBox* box, const void* ptr,
                           svBitVecVal* d) noexcept {
  if (box == nullptr || ptr == nullptr || d == nullptr) {
    return;
  }
  if (box->elem_dpi_type == svpp::ir::DpiTypeKind::kBitScalar) {
    d[0] = static_cast<svBitVecVal>(*static_cast<const svBit*>(ptr) & 1u);
    return;
  }
  if (box->elem_dpi_type == svpp::ir::DpiTypeKind::kLogicScalar) {
    d[0] = (*static_cast<const svLogic*>(ptr) == sv_1) ? 1u : 0u;
    return;
  }
  const size_t nbytes = box->WordsPerElem() * sizeof(svBitVecVal);
  if (box->elem_stride_bytes >= nbytes) {
    std::memcpy(d, ptr, nbytes);
  }
}

static void PutLogicVecAtPtr(svpp::dpi::detail::OpenArrayBox* box, void* ptr,
                             const svLogicVecVal* s) noexcept {
  if (box == nullptr || ptr == nullptr || s == nullptr) {
    return;
  }
  if (box->elem_dpi_type == svpp::ir::DpiTypeKind::kLogicScalar) {
    const uint32_t a = s[0].aval & 1u;
    const uint32_t b = s[0].bval & 1u;
    *static_cast<svLogic*>(ptr) = static_cast<svLogic>((b << 1u) | a);
    return;
  }
  if (box->elem_dpi_type == svpp::ir::DpiTypeKind::kBitScalar) {
    *static_cast<svBit*>(ptr) = ((s[0].bval & 1u) == 0u && (s[0].aval & 1u) != 0u) ? sv_1 : sv_0;
    return;
  }
  const size_t nbytes = box->WordsPerElem() * sizeof(svLogicVecVal);
  if (box->elem_dpi_type == svpp::ir::DpiTypeKind::kLogicVec && box->elem_stride_bytes >= nbytes) {
    std::memcpy(ptr, s, nbytes);
  }
}

static void GetLogicVecAtPtr(const svpp::dpi::detail::OpenArrayBox* box, const void* ptr,
                             svLogicVecVal* d) noexcept {
  if (box == nullptr || ptr == nullptr || d == nullptr) {
    return;
  }
  if (box->elem_dpi_type == svpp::ir::DpiTypeKind::kLogicScalar) {
    const auto v = static_cast<uint32_t>(*static_cast<const svLogic*>(ptr));
    d[0].aval = v & 1u;
    d[0].bval = (v >> 1u) & 1u;
    return;
  }
  if (box->elem_dpi_type == svpp::ir::DpiTypeKind::kBitScalar) {
    d[0].aval = static_cast<uint32_t>(*static_cast<const svBit*>(ptr) & 1u);
    d[0].bval = 0u;
    return;
  }
  const size_t nbytes = box->WordsPerElem() * sizeof(svLogicVecVal);
  if (box->elem_dpi_type == svpp::ir::DpiTypeKind::kLogicVec && box->elem_stride_bytes >= nbytes) {
    std::memcpy(d, ptr, nbytes);
  }
}

void svPutBitArrElem2VecVal(const svOpenArrayHandle d, const svBitVecVal* s, int indx1, int indx2) {
  PutBitVecAtPtr(static_cast<svpp::dpi::detail::OpenArrayBox*>(d),
                 svGetArrElemPtr2(d, indx1, indx2), s);
}

void svGetBitArrElem2VecVal(svBitVecVal* d, const svOpenArrayHandle s, int indx1, int indx2) {
  GetBitVecAtPtr(static_cast<const svpp::dpi::detail::OpenArrayBox*>(s),
                 svGetArrElemPtr2(s, indx1, indx2), d);
}

void svPutLogicArrElem2VecVal(const svOpenArrayHandle d, const svLogicVecVal* s, int indx1,
                              int indx2) {
  PutLogicVecAtPtr(static_cast<svpp::dpi::detail::OpenArrayBox*>(d),
                   svGetArrElemPtr2(d, indx1, indx2), s);
}

void svGetLogicArrElem2VecVal(svLogicVecVal* d, const svOpenArrayHandle s, int indx1, int indx2) {
  GetLogicVecAtPtr(static_cast<const svpp::dpi::detail::OpenArrayBox*>(s),
                   svGetArrElemPtr2(s, indx1, indx2), d);
}

void svPutBitArrElem3VecVal(const svOpenArrayHandle d, const svBitVecVal* s, int indx1, int indx2,
                            int indx3) {
  PutBitVecAtPtr(static_cast<svpp::dpi::detail::OpenArrayBox*>(d),
                 svGetArrElemPtr3(d, indx1, indx2, indx3), s);
}

void svGetBitArrElem3VecVal(svBitVecVal* d, const svOpenArrayHandle s, int indx1, int indx2,
                            int indx3) {
  GetBitVecAtPtr(static_cast<const svpp::dpi::detail::OpenArrayBox*>(s),
                 svGetArrElemPtr3(s, indx1, indx2, indx3), d);
}

void svPutLogicArrElem3VecVal(const svOpenArrayHandle d, const svLogicVecVal* s, int indx1,
                              int indx2, int indx3) {
  PutLogicVecAtPtr(static_cast<svpp::dpi::detail::OpenArrayBox*>(d),
                   svGetArrElemPtr3(d, indx1, indx2, indx3), s);
}

void svGetLogicArrElem3VecVal(svLogicVecVal* d, const svOpenArrayHandle s, int indx1, int indx2,
                              int indx3) {
  GetLogicVecAtPtr(static_cast<const svpp::dpi::detail::OpenArrayBox*>(s),
                   svGetArrElemPtr3(s, indx1, indx2, indx3), d);
}

void svPutLogicArrElemVecVal(const svOpenArrayHandle d, const svLogicVecVal* s, int indx1, ...) {
  if (d == nullptr || s == nullptr) {
    return;
  }
  auto* box = static_cast<svpp::dpi::detail::OpenArrayBox*>(d);
  if (box->dims.empty()) {
    return;
  }
  size_t lin = 0;
  if (!svpp::dpi::detail::NormalizeDimIndex(box->dims[0], indx1, lin)) {
    return;
  }
  if (box->dims.size() > 1u) {
    va_list ap;
    va_start(ap, indx1);
    for (size_t dim = 1u; dim < box->dims.size(); ++dim) {
      size_t nd = 0;
      if (!svpp::dpi::detail::NormalizeDimIndex(box->dims[dim], va_arg(ap, int), nd)) {
        va_end(ap);
        return;
      }
      lin = lin * box->dims[dim].count + nd;
    }
    va_end(ap);
  }
  PutLogicVecAtPtr(box, svpp::dpi::detail::ElemPtrAtLinear(box, lin), s);
}

void svGetLogicArrElemVecVal(svLogicVecVal* d, const svOpenArrayHandle s, int indx1, ...) {
  if (d == nullptr || s == nullptr) {
    return;
  }
  auto* box = static_cast<svpp::dpi::detail::OpenArrayBox*>(s);
  if (box->dims.empty()) {
    return;
  }
  size_t lin = 0;
  if (!svpp::dpi::detail::NormalizeDimIndex(box->dims[0], indx1, lin)) {
    return;
  }
  if (box->dims.size() > 1u) {
    va_list ap;
    va_start(ap, indx1);
    for (size_t dim = 1u; dim < box->dims.size(); ++dim) {
      size_t nd = 0;
      if (!svpp::dpi::detail::NormalizeDimIndex(box->dims[dim], va_arg(ap, int), nd)) {
        va_end(ap);
        return;
      }
      lin = lin * box->dims[dim].count + nd;
    }
    va_end(ap);
  }
  GetLogicVecAtPtr(box, svpp::dpi::detail::ElemPtrAtLinear(box, lin), d);
}

}  // extern "C"
