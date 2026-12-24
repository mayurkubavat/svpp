/**
 * @file lower_gate_switch_util.hpp
 * @brief Stateless strength/delay token helpers and packed bit-select resolution for
 *        `lower_gate_switch.cpp`.
 */
#pragma once

#include <fmt/format.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <limits>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>

#include "lower_internal.hpp"

namespace svpp::frontend::detail {

[[nodiscard]] inline ir::StrengthLevel ConvertDriveStrength(lang::DriveStrength ds,
                                                            ir::StrengthLevel fallback) noexcept {
  switch (ds) {
    case lang::DriveStrength::kNone:
      return fallback;
    case lang::DriveStrength::kSupply0:
    case lang::DriveStrength::kSupply1:
      return ir::StrengthLevel::kSupply;
    case lang::DriveStrength::kStrong0:
    case lang::DriveStrength::kStrong1:
      return ir::StrengthLevel::kStrong;
    case lang::DriveStrength::kPull0:
    case lang::DriveStrength::kPull1:
      return ir::StrengthLevel::kPull;
    case lang::DriveStrength::kWeak0:
    case lang::DriveStrength::kWeak1:
      return ir::StrengthLevel::kWeak;
    case lang::DriveStrength::kHighz0:
    case lang::DriveStrength::kHighz1:
      return ir::StrengthLevel::kHighZ;
  }
  return fallback;
}

[[nodiscard]] inline ir::DriveStrengthPair ConvertDriveStrengthPair(
    const lang::DriveStrengthSpec& spec) noexcept {
  return ir::DriveStrengthPair{
      .s0 = ConvertDriveStrength(spec.strength0, ir::StrengthLevel::kStrong),
      .s1 = ConvertDriveStrength(spec.strength1, ir::StrengthLevel::kStrong),
  };
}

[[nodiscard]] inline ir::StrengthLevel ConvertChargeStrength(lang::ChargeStrength cs) noexcept {
  switch (cs) {
    case lang::ChargeStrength::kSmall:
      return ir::StrengthLevel::kSmall;
    case lang::ChargeStrength::kMedium:
    case lang::ChargeStrength::kNone:
      return ir::StrengthLevel::kMedium;
    case lang::ChargeStrength::kLarge:
      return ir::StrengthLevel::kLarge;
  }
  return ir::StrengthLevel::kMedium;
}

[[nodiscard]] inline std::optional<ir::SwitchPrimKind> ParseSwitchPrimKind(
    std::string_view kw) noexcept {
  static constexpr std::array<std::pair<std::string_view, ir::SwitchPrimKind>, 12> kTable = {{
      {"nmos", ir::SwitchPrimKind::kNmos},
      {"pmos", ir::SwitchPrimKind::kPmos},
      {"cmos", ir::SwitchPrimKind::kCmos},
      {"rnmos", ir::SwitchPrimKind::kRnmos},
      {"rpmos", ir::SwitchPrimKind::kRpmos},
      {"rcmos", ir::SwitchPrimKind::kRcmos},
      {"tran", ir::SwitchPrimKind::kTran},
      {"rtran", ir::SwitchPrimKind::kRtran},
      {"tranif0", ir::SwitchPrimKind::kTranif0},
      {"tranif1", ir::SwitchPrimKind::kTranif1},
      {"rtranif0", ir::SwitchPrimKind::kRtranif0},
      {"rtranif1", ir::SwitchPrimKind::kRtranif1},
  }};
  for (const auto& [name, kind] : kTable) {
    if (name == kw) {
      return kind;
    }
  }
  return std::nullopt;
}

[[nodiscard]] inline std::optional<double> ParseTokenNumber(std::string_view text) noexcept {
  if (text.empty()) {
    return std::nullopt;
  }
  std::string tmp;
  tmp.reserve(text.size());
  for (char c : text) {
    if (c != '_') {
      tmp.push_back(c);
    }
  }
  char* end = nullptr;
  const double v = std::strtod(tmp.c_str(), &end);
  if (end == tmp.c_str() || *end != '\0' || !std::isfinite(v)) {
    return std::nullopt;
  }
  return v;
}

[[nodiscard]] inline uint64_t PackLocKey(SourceLoc loc) noexcept {
  return (static_cast<uint64_t>(loc.file & 0xFFFFFu) << 44u) |
         (static_cast<uint64_t>(loc.line & 0xFFFFFFu) << 20u) |
         static_cast<uint64_t>(loc.column & 0xFFFFFu);
}

[[nodiscard]] inline std::optional<double> ParseDelayScalar(std::span<const lang::Token> toks,
                                                            size_t& pos, size_t limit,
                                                            const lang::ElaboratedInstance* elab) {
  if (pos >= limit) {
    return std::nullopt;
  }
  double sign = 1.0;
  if (toks[pos].text == "-") {
    sign = -1.0;
    ++pos;
  } else if (toks[pos].text == "+") {
    ++pos;
  }
  if (pos >= limit) {
    return std::nullopt;
  }
  if (const auto num = ParseTokenNumber(toks[pos].text); num.has_value()) {
    ++pos;
    return sign * (*num);
  }
  if (elab != nullptr && toks[pos].kind == lang::TokenKind::kIdent) {
    if (const auto* pv = elab->FindParam(toks[pos].text); pv != nullptr) {
      if (const auto* lv = std::get_if<Logic4>(pv); lv != nullptr) {
        if (const auto uv = lv->ToU64(); uv.has_value()) {
          ++pos;
          return sign * static_cast<double>(*uv);
        }
      } else if (const auto* dv = std::get_if<double>(pv); dv != nullptr && std::isfinite(*dv)) {
        ++pos;
        return sign * (*dv);
      }
    }
  }
  return std::nullopt;
}

[[nodiscard]] inline ir::DelayTriplet ParseDelayTripletTokens(
    std::span<const lang::Token> toks, size_t& pos, size_t limit,
    const lang::ElaboratedInstance* elab) {
  const auto v0 = ParseDelayScalar(toks, pos, limit, elab);
  if (!v0.has_value()) {
    return ir::DelayTriplet{};
  }
  if (pos < limit && toks[pos].text == ":") {
    ++pos;
    const auto v1 = ParseDelayScalar(toks, pos, limit, elab);
    std::optional<double> v2;
    if (pos < limit && toks[pos].text == ":") {
      ++pos;
      v2 = ParseDelayScalar(toks, pos, limit, elab);
    }
    return ir::DelayTriplet{.min_val = v0, .typ_val = v1, .max_val = v2};
  }
  return ir::DelayTriplet::Single(*v0);
}

[[nodiscard]] inline ir::DelayTuple ParseHashDelayAt(std::span<const lang::Token> toks,
                                                     size_t hash_idx,
                                                     const lang::ElaboratedInstance* elab) {
  ir::DelayTuple tup;
  size_t pos = hash_idx + 1u;
  if (pos >= toks.size()) {
    return tup;
  }
  if (toks[pos].text == "(") {
    ++pos;
    size_t depth = 1;
    size_t end = pos;
    while (end < toks.size() && depth > 0u) {
      if (toks[end].text == "(") {
        ++depth;
      } else if (toks[end].text == ")") {
        --depth;
        if (depth == 0u) {
          break;
        }
      }
      ++end;
    }
    while (pos < end) {
      if (toks[pos].text == "(") {
        ++pos;
        ir::DelayTriplet tri = ParseDelayTripletTokens(toks, pos, end, elab);
        if (tri.HasAny()) {
          tup.values.push_back(tri);
        }
        while (pos < end && toks[pos].text != ")") {
          ++pos;
        }
        if (pos < end && toks[pos].text == ")") {
          ++pos;
        }
      } else {
        ir::DelayTriplet tri = ParseDelayTripletTokens(toks, pos, end, elab);
        if (tri.HasAny()) {
          tup.values.push_back(tri);
        } else {
          ++pos;
        }
      }
      if (pos < end && toks[pos].text == ",") {
        ++pos;
      }
    }
    return tup;
  }
  ir::DelayTriplet tri = ParseDelayTripletTokens(toks, pos, toks.size(), elab);
  if (tri.HasAny()) {
    tup.values.push_back(tri);
  }
  return tup;
}

[[nodiscard]] inline bool IsStrengthKw(std::string_view s) noexcept {
  static constexpr std::array<std::string_view, 13> kKws = {
      "supply0", "supply1", "strong0", "strong1", "pull0",  "pull1", "weak0",
      "weak1",   "highz0",  "highz1",  "small",   "medium", "large"};
  return std::ranges::find(kKws, s) != kKws.end();
}

[[nodiscard]] inline bool IsNetDeclKw(std::string_view s) noexcept {
  static constexpr std::array<std::string_view, 13> kKws = {
      "wire",  "tri",    "tri0",    "tri1",    "wand",  "wor",         "triand",
      "trior", "trireg", "supply0", "supply1", "uwire", "interconnect"};
  return std::ranges::find(kKws, s) != kKws.end();
}

inline void SkipBalanced(std::span<const lang::Token> toks, size_t& pos, size_t limit,
                         std::string_view open_ch, std::string_view close_ch) noexcept {
  int depth = 1;
  ++pos;
  while (pos < limit && depth > 0) {
    if (toks[pos].text == open_ch) {
      ++depth;
    } else if (toks[pos].text == close_ch) {
      --depth;
    }
    ++pos;
  }
}

[[nodiscard]] inline double ScopeUnitToPrecisionScale(const ir::SimDesign& design,
                                                      ScopeId scope_id) noexcept {
  const ir::SimScope& sc = design.scopes[scope_id.Index()];
  const int32_t scope_unit = sc.has_timescale ? sc.timescale.unit_exp : design.timescale.unit_exp;
  const int32_t exp_diff = scope_unit - design.timescale.precision_exp;
  return std::pow(10.0, static_cast<double>(exp_diff));
}

/// @brief Computes packed dimension metadata (`elem_width`, `dim_lsb`, `dim_descending`) at
///        dimension depth `peeled` for a packed vector or multi-dimensional packed array.
[[nodiscard]] inline OuterPackedDim PackedDimAtDepth(const lang::ResolvedType* rt,
                                                     uint32_t total_width, int32_t fallback_msb,
                                                     int32_t fallback_lsb, size_t peeled) noexcept {
  if (rt != nullptr && !rt->packed_dims.empty()) {
    if (peeled >= rt->packed_dims.size()) {
      return OuterPackedDim{.elem_width = 0u, .dim_lsb = 0, .dim_descending = true};
    }
    uint64_t rem_w = std::max<uint32_t>(1u, total_width);
    for (size_t i = 0u; i <= peeled; ++i) {
      const auto [hi, lo] = rt->packed_dims[i];
      const uint64_t diff =
          (hi >= lo) ? static_cast<uint64_t>(static_cast<int64_t>(hi) - static_cast<int64_t>(lo))
                     : static_cast<uint64_t>(static_cast<int64_t>(lo) - static_cast<int64_t>(hi));
      const uint64_t span = diff + 1u;
      if (i == peeled) {
        const uint32_t ew = static_cast<uint32_t>(std::max<uint64_t>(1u, rem_w / span));
        return OuterPackedDim{.elem_width = ew, .dim_lsb = lo, .dim_descending = (hi >= lo)};
      }
      rem_w = std::max<uint64_t>(1u, rem_w / span);
    }
  }
  if (peeled == 0u) {
    if (rt != nullptr) {
      if (rt->packed_elem_width > 0u) {
        return OuterPackedDim{
            .elem_width = rt->packed_elem_width, .dim_lsb = 0, .dim_descending = true};
      }
      return OuterPackedDim{
          .elem_width = 1u, .dim_lsb = rt->lsb, .dim_descending = (rt->msb >= rt->lsb)};
    }
    return OuterPackedDim{.elem_width = 1u,
                          .dim_lsb = fallback_lsb,
                          .dim_descending = (fallback_msb >= fallback_lsb)};
  }
  if (peeled == 1u && rt != nullptr && rt->packed_elem_width > 0u) {
    return OuterPackedDim{.elem_width = 1u, .dim_lsb = 0, .dim_descending = true};
  }
  return OuterPackedDim{.elem_width = 0u, .dim_lsb = 0, .dim_descending = true};
}

/// @brief Resolves a chain of static packed `IndexExpr`s and an optional outermost `SliceExpr`
///        into a zero-based `(bit_lsb, bit_width)` sub-range of a packed vector of `total_width`.
template <typename EvalI64Fn, typename EvalWidthFn>
[[nodiscard]] inline Result<std::pair<uint32_t, uint32_t>> ResolvePackedSelectRange(
    const lang::ResolvedType* rt, uint32_t total_width, int32_t fallback_msb, int32_t fallback_lsb,
    std::span<const lang::Expr* const> packed_indices, const lang::SliceExpr* outer_slice,
    EvalI64Fn&& eval_i64, EvalWidthFn&& eval_indexed_width, SourceLoc err_loc) {
  uint32_t acc_lsb = 0u;
  uint32_t cur_w = total_width;
  size_t peeled = 0u;

  for (const lang::Expr* idx_expr : packed_indices) {
    const OuterPackedDim dim =
        PackedDimAtDepth(rt, total_width, fallback_msb, fallback_lsb, peeled);
    if (dim.elem_width == 0u || dim.elem_width > cur_w) {
      return std::unexpected(Error::Make(ErrorCode::kElaboration,
                                         "too many packed indices on terminal/alias",
                                         idx_expr != nullptr ? idx_expr->loc : err_loc));
    }
    SVPP_ASSIGN_OR_RETURN(const int64_t idx_val, eval_i64(*idx_expr));
    const int64_t rel_lsb =
        SafePackedConstBitLsb(idx_val, dim.dim_lsb, dim.dim_descending, dim.elem_width);
    if (rel_lsb < 0 || static_cast<uint64_t>(rel_lsb) + static_cast<uint64_t>(dim.elem_width) >
                           static_cast<uint64_t>(cur_w)) {
      return std::unexpected(Error::Make(
          ErrorCode::kElaboration, fmt::format("packed bit/slice index {} out of bounds", idx_val),
          idx_expr->loc));
    }
    acc_lsb += static_cast<uint32_t>(rel_lsb);
    cur_w = dim.elem_width;
    ++peeled;
  }

  if (outer_slice != nullptr) {
    if (outer_slice->lhs == nullptr || outer_slice->rhs == nullptr) {
      return std::unexpected(Error::Make(ErrorCode::kElaboration,
                                         "invalid slice on switch or alias terminal", err_loc));
    }
    const OuterPackedDim dim =
        PackedDimAtDepth(rt, total_width, fallback_msb, fallback_lsb, peeled);
    if (dim.elem_width == 0u || dim.elem_width > cur_w) {
      return std::unexpected(Error::Make(ErrorCode::kElaboration,
                                         "unsupported packed slice on switch or alias terminal",
                                         err_loc));
    }
    int64_t rel_lsb = 0;
    uint32_t slice_w = 1u;
    if (outer_slice->kind == lang::SliceKind::kConstRange) {
      SVPP_ASSIGN_OR_RETURN(const int64_t hi, eval_i64(*outer_slice->lhs));
      SVPP_ASSIGN_OR_RETURN(const int64_t lo, eval_i64(*outer_slice->rhs));
      const uint64_t diff = (hi >= lo) ? (static_cast<uint64_t>(hi) - static_cast<uint64_t>(lo))
                                       : (static_cast<uint64_t>(lo) - static_cast<uint64_t>(hi));
      if (diff == std::numeric_limits<uint64_t>::max()) {
        return std::unexpected(
            Error::Make(ErrorCode::kElaboration, "out-of-range slice on alias terminal", err_loc));
      }
      const uint64_t span = diff + 1u;
      if (span > static_cast<uint64_t>(std::numeric_limits<uint32_t>::max()) / dim.elem_width) {
        return std::unexpected(
            Error::Make(ErrorCode::kElaboration, "out-of-range slice on alias terminal", err_loc));
      }
      const int64_t lsb_elem = dim.dim_descending ? std::min(hi, lo) : std::max(hi, lo);
      rel_lsb = SafePackedConstBitLsb(lsb_elem, dim.dim_lsb, dim.dim_descending, dim.elem_width);
      slice_w = static_cast<uint32_t>(span * dim.elem_width);
    } else {
      SVPP_ASSIGN_OR_RETURN(const int64_t base_i, eval_i64(*outer_slice->lhs));
      SVPP_ASSIGN_OR_RETURN(const uint32_t w_elems, eval_indexed_width(*outer_slice->rhs));
      if (w_elems == 0u || w_elems > std::numeric_limits<uint32_t>::max() / dim.elem_width) {
        return std::unexpected(
            Error::Make(ErrorCode::kElaboration, "out-of-range slice on alias terminal", err_loc));
      }
      const int64_t elem_off =
          (outer_slice->kind == lang::SliceKind::kIndexedPlus)
              ? (dim.dim_descending ? 0 : static_cast<int64_t>(w_elems) - 1)
              : (dim.dim_descending ? -(static_cast<int64_t>(w_elems) - 1) : 0);
      rel_lsb =
          SafePackedConstBitLsb(base_i, dim.dim_lsb, dim.dim_descending, dim.elem_width, elem_off);
      slice_w = w_elems * dim.elem_width;
    }
    if (rel_lsb < 0 || static_cast<uint64_t>(rel_lsb) + static_cast<uint64_t>(slice_w) >
                           static_cast<uint64_t>(cur_w)) {
      return std::unexpected(
          Error::Make(ErrorCode::kElaboration, "out-of-range slice on alias terminal", err_loc));
    }
    acc_lsb += static_cast<uint32_t>(rel_lsb);
    cur_w = slice_w;
  }

  return std::pair<uint32_t, uint32_t>{acc_lsb, cur_w};
}

}  // namespace svpp::frontend::detail
