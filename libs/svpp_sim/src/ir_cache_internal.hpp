// =============================================================================
// svpp_sim/src/ir_cache_internal.hpp — Private Binary Codec for SimDesign Cache
// =============================================================================

/// @file ir_cache_internal.hpp
/// @brief Private binary framing and cursor helpers shared by SimDesign IR cache codecs.

#pragma once

#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "svpp/base/error.hpp"
#include "svpp/base/logic4.hpp"
#include "svpp/ir/design.hpp"

namespace svpp::sim::ir_cache_detail {

inline constexpr size_t kMaxCacheElements = 1'000'000u;

struct BinWriter {
  std::vector<uint8_t> buf;

  void U8(uint8_t v) { buf.push_back(v); }
  void Bool(bool v) { U8(v ? 1u : 0u); }
  void U32(uint32_t v) {
    for (uint32_t i = 0; i < 4u; ++i) {
      buf.push_back(static_cast<uint8_t>((v >> (i * 8u)) & 0xFFu));
    }
  }
  void I32(int32_t v) { U32(static_cast<uint32_t>(v)); }
  void U64(uint64_t v) {
    for (uint32_t i = 0; i < 8u; ++i) {
      buf.push_back(static_cast<uint8_t>((v >> (i * 8u)) & 0xFFu));
    }
  }
  void I64(int64_t v) { U64(static_cast<uint64_t>(v)); }
  void Str(std::string_view s) {
    U32(static_cast<uint32_t>(s.size()));
    buf.insert(buf.end(), s.begin(), s.end());
  }
  void Loc(const SourceLoc& loc) {
    U32(loc.file);
    U32(loc.line);
    U32(loc.column);
  }
  void Logic(const Logic4& v) {
    U32(v.Width());
    Bool(v.IsSigned());
    const auto vw = v.ValWords();
    const auto xw = v.XzWords();
    U32(static_cast<uint32_t>(vw.size()));
    for (uint32_t w : vw) {
      U32(w);
    }
    for (uint32_t w : xw) {
      U32(w);
    }
  }
};

struct BinReader {
  std::span<const uint8_t> data;
  size_t pos = 0;
  bool ok = true;

  bool Need(size_t n) noexcept {
    if (!ok || n > data.size() - pos) {
      ok = false;
      return false;
    }
    return true;
  }
  uint8_t U8() noexcept {
    if (!Need(1u)) {
      return 0u;
    }
    return data[pos++];
  }
  bool Bool() noexcept { return U8() != 0u; }
  uint32_t U32() noexcept {
    if (!Need(4u)) {
      return 0u;
    }
    uint32_t v = 0;
    for (uint32_t i = 0; i < 4u; ++i) {
      v |= static_cast<uint32_t>(data[pos++]) << (i * 8u);
    }
    return v;
  }
  int32_t I32() noexcept { return static_cast<int32_t>(U32()); }
  uint64_t U64() noexcept {
    if (!Need(8u)) {
      return 0u;
    }
    uint64_t v = 0;
    for (uint32_t i = 0; i < 8u; ++i) {
      v |= static_cast<uint64_t>(data[pos++]) << (i * 8u);
    }
    return v;
  }
  int64_t I64() noexcept { return static_cast<int64_t>(U64()); }
  std::string Str() {
    const uint32_t n = U32();
    if (!Need(n)) {
      return {};
    }
    std::string s(reinterpret_cast<const char*>(data.data() + pos), n);
    pos += n;
    return s;
  }
  SourceLoc Loc() noexcept {
    SourceLoc l;
    l.file = U32();
    l.line = U32();
    l.column = U32();
    return l;
  }
  Logic4 Logic() {
    const uint32_t w = U32();
    const bool sg = Bool();
    const uint32_t wc = U32();
    if (!ok || wc == 0u || wc > 4096u) {
      ok = false;
      return Logic4::Zero(1);
    }
    std::vector<uint32_t> vw(wc);
    std::vector<uint32_t> xw(wc);
    for (uint32_t i = 0; i < wc; ++i) {
      vw[i] = U32();
    }
    for (uint32_t i = 0; i < wc; ++i) {
      xw[i] = U32();
    }
    if (!ok) {
      return Logic4::Zero(1);
    }
    return Logic4::FromPlanesSpan(w == 0u ? 1u : w, sg, vw, xw);
  }
};

Status WriteSliceTarget(BinWriter& w, const std::optional<ir::BitSliceTarget>& sl);
Result<std::optional<ir::BitSliceTarget>> ReadSliceTarget(BinReader& r);
Status WriteLvalue(BinWriter& w, const ir::IrLvalue& lv);
Result<ir::IrLvalue> ReadLvalue(BinReader& r);
Status WriteExpr(BinWriter& w, const ir::IrExpr* expr);
Result<ir::IrExprPtr> ReadExpr(BinReader& r);
Status WriteStmt(BinWriter& w, const ir::IrStmt* stmt);
Result<ir::IrStmtPtr> ReadStmt(BinReader& r);
Status WriteGateSpec(BinWriter& w, const std::optional<ir::GateEvalSpec>& spec);
Result<std::optional<ir::GateEvalSpec>> ReadGateSpec(BinReader& r);

}  // namespace svpp::sim::ir_cache_detail
