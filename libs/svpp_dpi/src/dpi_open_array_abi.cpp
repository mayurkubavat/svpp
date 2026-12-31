// =============================================================================
// libs/svpp_dpi/src/dpi_open_array_abi.cpp — IEEE 1800-2023 Annex I C ABI
// Part-Select, Open-Array Query & Element Access Entry Points
// =============================================================================
//
// @file dpi_open_array_abi.cpp
// @brief Implements the `extern "C"` IEEE 1800-2023 Annex I part-select and
//        open-array query/indexing/vector transfer entry points.
//
// Invariants:
//   - All 1D/2D/3D and variadic vector transfer entry points delegate to the
//     type-checked `PutBitVecAtPtr`/`GetBitVecAtPtr`/`PutLogicVecAtPtr`/
//     `GetLogicVecAtPtr` helpers in `dpi_open_array.cpp`.
//   - `svGetArrElemPtr2`/`svGetArrElemPtr3` require exact dimension counts
//     (`dims.size() == 2` and `dims.size() == 3`), and all variadic index walks
//     share `ResolveVariadicElemPtr()`.
//   - Bit-index and word-count math avoids signed 32-bit overflow.
// =============================================================================

#include <algorithm>
#include <cstdarg>
#include <cstddef>
#include <cstdint>
#include <limits>

#include "dpi_internal.hpp"

namespace svpp::dpi::detail {

namespace {

void* ResolveVariadicElemPtr(OpenArrayBox* box, int indx1, va_list ap) noexcept {
  if (box == nullptr || box->dims.empty()) {
    return nullptr;
  }
  size_t lin = 0;
  if (!NormalizeDimIndex(box->dims[0], indx1, lin)) {
    return nullptr;
  }
  for (size_t d = 1u; d < box->dims.size(); ++d) {
    const int idx = va_arg(ap, int);
    size_t nd = 0;
    if (!NormalizeDimIndex(box->dims[d], idx, nd)) {
      return nullptr;
    }
    const auto dim_count = static_cast<size_t>(box->dims[d].count);
    if (dim_count > 0u && lin > (std::numeric_limits<size_t>::max() - nd) / dim_count) {
      return nullptr;
    }
    lin = lin * dim_count + nd;
  }
  return ElemPtrAtLinear(box, lin);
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
  anchor ^= reinterpret_cast<uintptr_t>(&svPutBitArrElemVecVal);
  anchor ^= reinterpret_cast<uintptr_t>(&svGetBitArrElemVecVal);
  anchor ^= reinterpret_cast<uintptr_t>(&svPutLogicArrElemVecVal);
  anchor ^= reinterpret_cast<uintptr_t>(&svGetLogicArrElemVecVal);
  anchor ^= reinterpret_cast<uintptr_t>(&svGetBitArrElem);
  anchor ^= reinterpret_cast<uintptr_t>(&svGetBitArrElem1);
  anchor ^= reinterpret_cast<uintptr_t>(&svGetBitArrElem2);
  anchor ^= reinterpret_cast<uintptr_t>(&svGetBitArrElem3);
  anchor ^= reinterpret_cast<uintptr_t>(&svGetLogicArrElem);
  anchor ^= reinterpret_cast<uintptr_t>(&svGetLogicArrElem1);
  anchor ^= reinterpret_cast<uintptr_t>(&svGetLogicArrElem2);
  anchor ^= reinterpret_cast<uintptr_t>(&svGetLogicArrElem3);
  anchor ^= reinterpret_cast<uintptr_t>(&svPutBitArrElem);
  anchor ^= reinterpret_cast<uintptr_t>(&svPutBitArrElem1);
  anchor ^= reinterpret_cast<uintptr_t>(&svPutBitArrElem2);
  anchor ^= reinterpret_cast<uintptr_t>(&svPutBitArrElem3);
  anchor ^= reinterpret_cast<uintptr_t>(&svPutLogicArrElem);
  anchor ^= reinterpret_cast<uintptr_t>(&svPutLogicArrElem1);
  anchor ^= reinterpret_cast<uintptr_t>(&svPutLogicArrElem2);
  anchor ^= reinterpret_cast<uintptr_t>(&svPutLogicArrElem3);
}

}  // namespace svpp::dpi::detail

extern "C" {

void svGetPartselBit(svBitVecVal* d, const svBitVecVal* s, int i, int w) {
  if (d == nullptr || s == nullptr || i < 0 || w <= 0) {
    return;
  }
  const auto wu = static_cast<size_t>(w);
  const auto iu = static_cast<size_t>(i);
  if (wu > static_cast<size_t>(std::numeric_limits<int>::max()) - iu) {
    return;
  }
  const size_t nwords = (wu + 31u) / 32u;
  for (size_t k = 0; k < nwords; ++k) {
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
  const auto wu = static_cast<size_t>(w);
  const auto iu = static_cast<size_t>(i);
  if (wu > static_cast<size_t>(std::numeric_limits<int>::max()) - iu) {
    return;
  }
  const size_t nwords = (wu + 31u) / 32u;
  for (size_t k = 0; k < nwords; ++k) {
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
  if (i > std::numeric_limits<int>::max() - lim) {
    return;
  }
  for (int b = 0; b < lim; ++b) {
    svPutBitselBit(d, i + b, static_cast<svBit>((s >> static_cast<unsigned>(b)) & 1u));
  }
}

void svPutPartselLogic(svLogicVecVal* d, const svLogicVecVal s, int i, int w) {
  if (d == nullptr || i < 0 || w <= 0) {
    return;
  }
  const int lim = std::min(w, 32);
  if (i > std::numeric_limits<int>::max() - lim) {
    return;
  }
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
  if (box->elem_stride_bytes > 0u &&
      box->total_elems >
          static_cast<size_t>(std::numeric_limits<int>::max()) / box->elem_stride_bytes) {
    return std::numeric_limits<int>::max();
  }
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
  if (box->dims.size() != 1u) {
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
  if (box->dims.size() != 2u) {
    return nullptr;
  }
  size_t n1 = 0;
  size_t n2 = 0;
  if (!svpp::dpi::detail::NormalizeDimIndex(box->dims[0], indx1, n1) ||
      !svpp::dpi::detail::NormalizeDimIndex(box->dims[1], indx2, n2)) {
    return nullptr;
  }
  const auto d1 = static_cast<size_t>(box->dims[1].count);
  if (d1 > 0u && n1 > (std::numeric_limits<size_t>::max() - n2) / d1) {
    return nullptr;
  }
  return svpp::dpi::detail::ElemPtrAtLinear(box, n1 * d1 + n2);
}

void* svGetArrElemPtr3(const svOpenArrayHandle h, int indx1, int indx2, int indx3) {
  if (h == nullptr) {
    return nullptr;
  }
  auto* box = static_cast<svpp::dpi::detail::OpenArrayBox*>(h);
  if (box->dims.size() != 3u) {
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
  const auto d1 = static_cast<size_t>(box->dims[1].count);
  const auto d2 = static_cast<size_t>(box->dims[2].count);
  if ((d1 > 0u && n1 > (std::numeric_limits<size_t>::max() - n2) / d1)) {
    return nullptr;
  }
  const size_t p12 = n1 * d1 + n2;
  if (d2 > 0u && p12 > (std::numeric_limits<size_t>::max() - n3) / d2) {
    return nullptr;
  }
  return svpp::dpi::detail::ElemPtrAtLinear(box, p12 * d2 + n3);
}

void* svGetArrElemPtr(const svOpenArrayHandle h, int indx1, ...) {
  auto* box = static_cast<svpp::dpi::detail::OpenArrayBox*>(h);
  va_list ap;
  va_start(ap, indx1);
  void* ptr = svpp::dpi::detail::ResolveVariadicElemPtr(box, indx1, ap);
  va_end(ap);
  return ptr;
}

void svPutBitArrElem1VecVal(const svOpenArrayHandle d, const svBitVecVal* s, int indx1) {
  svpp::dpi::detail::PutBitVecAtPtr(static_cast<svpp::dpi::detail::OpenArrayBox*>(d),
                                    svGetArrElemPtr1(d, indx1), s);
}

void svGetBitArrElem1VecVal(svBitVecVal* d, const svOpenArrayHandle s, int indx1) {
  svpp::dpi::detail::GetBitVecAtPtr(static_cast<const svpp::dpi::detail::OpenArrayBox*>(s),
                                    svGetArrElemPtr1(s, indx1), d);
}

void svPutLogicArrElem1VecVal(const svOpenArrayHandle d, const svLogicVecVal* s, int indx1) {
  svpp::dpi::detail::PutLogicVecAtPtr(static_cast<svpp::dpi::detail::OpenArrayBox*>(d),
                                      svGetArrElemPtr1(d, indx1), s);
}

void svGetLogicArrElem1VecVal(svLogicVecVal* d, const svOpenArrayHandle s, int indx1) {
  svpp::dpi::detail::GetLogicVecAtPtr(static_cast<const svpp::dpi::detail::OpenArrayBox*>(s),
                                      svGetArrElemPtr1(s, indx1), d);
}

void svPutBitArrElem2VecVal(const svOpenArrayHandle d, const svBitVecVal* s, int indx1, int indx2) {
  svpp::dpi::detail::PutBitVecAtPtr(static_cast<svpp::dpi::detail::OpenArrayBox*>(d),
                                    svGetArrElemPtr2(d, indx1, indx2), s);
}

void svGetBitArrElem2VecVal(svBitVecVal* d, const svOpenArrayHandle s, int indx1, int indx2) {
  svpp::dpi::detail::GetBitVecAtPtr(static_cast<const svpp::dpi::detail::OpenArrayBox*>(s),
                                    svGetArrElemPtr2(s, indx1, indx2), d);
}

void svPutLogicArrElem2VecVal(const svOpenArrayHandle d, const svLogicVecVal* s, int indx1,
                              int indx2) {
  svpp::dpi::detail::PutLogicVecAtPtr(static_cast<svpp::dpi::detail::OpenArrayBox*>(d),
                                      svGetArrElemPtr2(d, indx1, indx2), s);
}

void svGetLogicArrElem2VecVal(svLogicVecVal* d, const svOpenArrayHandle s, int indx1, int indx2) {
  svpp::dpi::detail::GetLogicVecAtPtr(static_cast<const svpp::dpi::detail::OpenArrayBox*>(s),
                                      svGetArrElemPtr2(s, indx1, indx2), d);
}

void svPutBitArrElem3VecVal(const svOpenArrayHandle d, const svBitVecVal* s, int indx1, int indx2,
                            int indx3) {
  svpp::dpi::detail::PutBitVecAtPtr(static_cast<svpp::dpi::detail::OpenArrayBox*>(d),
                                    svGetArrElemPtr3(d, indx1, indx2, indx3), s);
}

void svGetBitArrElem3VecVal(svBitVecVal* d, const svOpenArrayHandle s, int indx1, int indx2,
                            int indx3) {
  svpp::dpi::detail::GetBitVecAtPtr(static_cast<const svpp::dpi::detail::OpenArrayBox*>(s),
                                    svGetArrElemPtr3(s, indx1, indx2, indx3), d);
}

void svPutLogicArrElem3VecVal(const svOpenArrayHandle d, const svLogicVecVal* s, int indx1,
                              int indx2, int indx3) {
  svpp::dpi::detail::PutLogicVecAtPtr(static_cast<svpp::dpi::detail::OpenArrayBox*>(d),
                                      svGetArrElemPtr3(d, indx1, indx2, indx3), s);
}

void svGetLogicArrElem3VecVal(svLogicVecVal* d, const svOpenArrayHandle s, int indx1, int indx2,
                              int indx3) {
  svpp::dpi::detail::GetLogicVecAtPtr(static_cast<const svpp::dpi::detail::OpenArrayBox*>(s),
                                      svGetArrElemPtr3(s, indx1, indx2, indx3), d);
}

void svPutBitArrElemVecVal(const svOpenArrayHandle d, const svBitVecVal* s, int indx1, ...) {
  auto* box = static_cast<svpp::dpi::detail::OpenArrayBox*>(d);
  va_list ap;
  va_start(ap, indx1);
  void* ptr = svpp::dpi::detail::ResolveVariadicElemPtr(box, indx1, ap);
  va_end(ap);
  svpp::dpi::detail::PutBitVecAtPtr(box, ptr, s);
}

void svGetBitArrElemVecVal(svBitVecVal* d, const svOpenArrayHandle s, int indx1, ...) {
  auto* box = static_cast<svpp::dpi::detail::OpenArrayBox*>(s);
  va_list ap;
  va_start(ap, indx1);
  void* ptr = svpp::dpi::detail::ResolveVariadicElemPtr(box, indx1, ap);
  va_end(ap);
  svpp::dpi::detail::GetBitVecAtPtr(box, ptr, d);
}

void svPutLogicArrElemVecVal(const svOpenArrayHandle d, const svLogicVecVal* s, int indx1, ...) {
  auto* box = static_cast<svpp::dpi::detail::OpenArrayBox*>(d);
  va_list ap;
  va_start(ap, indx1);
  void* ptr = svpp::dpi::detail::ResolveVariadicElemPtr(box, indx1, ap);
  va_end(ap);
  svpp::dpi::detail::PutLogicVecAtPtr(box, ptr, s);
}

void svGetLogicArrElemVecVal(svLogicVecVal* d, const svOpenArrayHandle s, int indx1, ...) {
  auto* box = static_cast<svpp::dpi::detail::OpenArrayBox*>(s);
  va_list ap;
  va_start(ap, indx1);
  void* ptr = svpp::dpi::detail::ResolveVariadicElemPtr(box, indx1, ap);
  va_end(ap);
  svpp::dpi::detail::GetLogicVecAtPtr(box, ptr, d);
}

svBit svGetBitArrElem(const svOpenArrayHandle s, int indx1, ...) {
  auto* box = static_cast<svpp::dpi::detail::OpenArrayBox*>(s);
  va_list ap;
  va_start(ap, indx1);
  void* ptr = svpp::dpi::detail::ResolveVariadicElemPtr(box, indx1, ap);
  va_end(ap);
  return svpp::dpi::detail::GetBitScalarAtPtr(box, ptr);
}

svBit svGetBitArrElem1(const svOpenArrayHandle s, int indx1) {
  return svpp::dpi::detail::GetBitScalarAtPtr(
      static_cast<const svpp::dpi::detail::OpenArrayBox*>(s), svGetArrElemPtr1(s, indx1));
}

svBit svGetBitArrElem2(const svOpenArrayHandle s, int indx1, int indx2) {
  return svpp::dpi::detail::GetBitScalarAtPtr(
      static_cast<const svpp::dpi::detail::OpenArrayBox*>(s), svGetArrElemPtr2(s, indx1, indx2));
}

svBit svGetBitArrElem3(const svOpenArrayHandle s, int indx1, int indx2, int indx3) {
  return svpp::dpi::detail::GetBitScalarAtPtr(
      static_cast<const svpp::dpi::detail::OpenArrayBox*>(s),
      svGetArrElemPtr3(s, indx1, indx2, indx3));
}

svLogic svGetLogicArrElem(const svOpenArrayHandle s, int indx1, ...) {
  auto* box = static_cast<svpp::dpi::detail::OpenArrayBox*>(s);
  va_list ap;
  va_start(ap, indx1);
  void* ptr = svpp::dpi::detail::ResolveVariadicElemPtr(box, indx1, ap);
  va_end(ap);
  return svpp::dpi::detail::GetLogicScalarAtPtr(box, ptr);
}

svLogic svGetLogicArrElem1(const svOpenArrayHandle s, int indx1) {
  return svpp::dpi::detail::GetLogicScalarAtPtr(
      static_cast<const svpp::dpi::detail::OpenArrayBox*>(s), svGetArrElemPtr1(s, indx1));
}

svLogic svGetLogicArrElem2(const svOpenArrayHandle s, int indx1, int indx2) {
  return svpp::dpi::detail::GetLogicScalarAtPtr(
      static_cast<const svpp::dpi::detail::OpenArrayBox*>(s), svGetArrElemPtr2(s, indx1, indx2));
}

svLogic svGetLogicArrElem3(const svOpenArrayHandle s, int indx1, int indx2, int indx3) {
  return svpp::dpi::detail::GetLogicScalarAtPtr(
      static_cast<const svpp::dpi::detail::OpenArrayBox*>(s),
      svGetArrElemPtr3(s, indx1, indx2, indx3));
}

void svPutBitArrElem(const svOpenArrayHandle d, svBit value, int indx1, ...) {
  auto* box = static_cast<svpp::dpi::detail::OpenArrayBox*>(d);
  va_list ap;
  va_start(ap, indx1);
  void* ptr = svpp::dpi::detail::ResolveVariadicElemPtr(box, indx1, ap);
  va_end(ap);
  svpp::dpi::detail::PutBitScalarAtPtr(box, ptr, value);
}

void svPutBitArrElem1(const svOpenArrayHandle d, svBit value, int indx1) {
  svpp::dpi::detail::PutBitScalarAtPtr(static_cast<svpp::dpi::detail::OpenArrayBox*>(d),
                                       svGetArrElemPtr1(d, indx1), value);
}

void svPutBitArrElem2(const svOpenArrayHandle d, svBit value, int indx1, int indx2) {
  svpp::dpi::detail::PutBitScalarAtPtr(static_cast<svpp::dpi::detail::OpenArrayBox*>(d),
                                       svGetArrElemPtr2(d, indx1, indx2), value);
}

void svPutBitArrElem3(const svOpenArrayHandle d, svBit value, int indx1, int indx2, int indx3) {
  svpp::dpi::detail::PutBitScalarAtPtr(static_cast<svpp::dpi::detail::OpenArrayBox*>(d),
                                       svGetArrElemPtr3(d, indx1, indx2, indx3), value);
}

void svPutLogicArrElem(const svOpenArrayHandle d, svLogic value, int indx1, ...) {
  auto* box = static_cast<svpp::dpi::detail::OpenArrayBox*>(d);
  va_list ap;
  va_start(ap, indx1);
  void* ptr = svpp::dpi::detail::ResolveVariadicElemPtr(box, indx1, ap);
  va_end(ap);
  svpp::dpi::detail::PutLogicScalarAtPtr(box, ptr, value);
}

void svPutLogicArrElem1(const svOpenArrayHandle d, svLogic value, int indx1) {
  svpp::dpi::detail::PutLogicScalarAtPtr(static_cast<svpp::dpi::detail::OpenArrayBox*>(d),
                                         svGetArrElemPtr1(d, indx1), value);
}

void svPutLogicArrElem2(const svOpenArrayHandle d, svLogic value, int indx1, int indx2) {
  svpp::dpi::detail::PutLogicScalarAtPtr(static_cast<svpp::dpi::detail::OpenArrayBox*>(d),
                                         svGetArrElemPtr2(d, indx1, indx2), value);
}

void svPutLogicArrElem3(const svOpenArrayHandle d, svLogic value, int indx1, int indx2, int indx3) {
  svpp::dpi::detail::PutLogicScalarAtPtr(static_cast<svpp::dpi::detail::OpenArrayBox*>(d),
                                         svGetArrElemPtr3(d, indx1, indx2, indx3), value);
}

}  // extern "C"
