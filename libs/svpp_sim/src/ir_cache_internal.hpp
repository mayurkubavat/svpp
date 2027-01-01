// =============================================================================
// svpp_sim/src/ir_cache_internal.hpp — Private Binary Codec for SimDesign Cache
// =============================================================================

/// @file ir_cache_internal.hpp
/// @brief Private binary framing, depth-bounded cursor helpers, and codec declarations
///        shared by SimDesign IR cache serialization translation units.

#pragma once

#include <algorithm>
#include <bit>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "svpp/base/error.hpp"
#include "svpp/base/logic4.hpp"
#include "svpp/ir/design.hpp"
#include "svpp/sim/ir_cache_codegen.hpp"

namespace svpp::sim::ir_cache_detail {

inline constexpr size_t kMaxCacheElements = 32'000'000u;
inline constexpr uint32_t kMaxCacheDepth = 4096u;
inline constexpr uint32_t kMaxLogic4Words = 1'048'576u;  ///< 33,554,432-bit wide vector cap.
using svpp::sim::kMaxHvlKind;
using svpp::sim::kMaxSysFuncKind;
inline constexpr uint8_t kMaxHvlKindRaw = static_cast<uint8_t>(kMaxHvlKind);

struct BinWriter {
  std::vector<uint8_t> buf;
  uint32_t depth = 0u;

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
  void F64(double v) { U64(std::bit_cast<uint64_t>(v)); }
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
  uint32_t depth = 0u;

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
  double F64() noexcept { return std::bit_cast<double>(U64()); }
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
    if (!ok || w == 0u || wc == 0u || wc > kMaxLogic4Words || WordCount(w) != wc ||
        !Need(static_cast<size_t>(wc) * 8u)) {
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
    return Logic4::FromPlanesSpan(w, sg, vw, xw);
  }
};

struct WriteDepthGuard {
  BinWriter& w;
  bool entered = false;
  explicit WriteDepthGuard(BinWriter& writer) noexcept : w(writer) {
    if (w.depth < kMaxCacheDepth) {
      ++w.depth;
      entered = true;
    }
  }
  ~WriteDepthGuard() {
    if (entered) {
      --w.depth;
    }
  }
  WriteDepthGuard(const WriteDepthGuard&) = delete;
  WriteDepthGuard& operator=(const WriteDepthGuard&) = delete;
};

struct ReadDepthGuard {
  BinReader& r;
  bool entered = false;
  explicit ReadDepthGuard(BinReader& reader) noexcept : r(reader) {
    if (r.depth >= kMaxCacheDepth) {
      r.ok = false;
    } else {
      ++r.depth;
      entered = true;
    }
  }
  ~ReadDepthGuard() {
    if (entered) {
      --r.depth;
    }
  }
  ReadDepthGuard(const ReadDepthGuard&) = delete;
  ReadDepthGuard& operator=(const ReadDepthGuard&) = delete;
};

template <typename Enum, Enum MaxVal>
[[nodiscard]] Enum ReadEnum(BinReader& r) noexcept {
  const uint8_t raw = r.U8();
  if (!r.ok || raw > static_cast<uint8_t>(MaxVal)) {
    r.ok = false;
    return static_cast<Enum>(0u);
  }
  return static_cast<Enum>(raw);
}

inline Result<uint32_t> ReadCount(BinReader& r, size_t max_elems = kMaxCacheElements,
                                  const char* msg = "IR cache element count invalid",
                                  size_t min_elem_bytes = 1u) {
  const uint32_t n = r.U32();
  const size_t step = (min_elem_bytes == 0u) ? 1u : min_elem_bytes;
  if (!r.ok || r.pos > r.data.size() || n > max_elems || n > (r.data.size() - r.pos) / step) {
    r.ok = false;
    return std::unexpected(Error::Make(ErrorCode::kIo, msg));
  }
  return n;
}

inline void WriteOptU32(BinWriter& w, const std::optional<uint32_t>& v) {
  w.Bool(v.has_value());
  if (v.has_value()) {
    w.U32(*v);
  }
}

inline std::optional<uint32_t> ReadOptU32(BinReader& r) noexcept {
  if (!r.Bool()) {
    return std::nullopt;
  }
  return r.U32();
}

inline void WriteOptionalU32(BinWriter& w, ir::OptionalU32 v) {
  w.Bool(v.has_value());
  if (v.has_value()) {
    w.U32(*v);
  }
}

inline ir::OptionalU32 ReadOptionalU32(BinReader& r) noexcept {
  if (!r.Bool()) {
    return ir::OptionalU32{};
  }
  return ir::OptionalU32(r.U32());
}

inline void WriteOptBool(BinWriter& w, const std::optional<bool>& v) {
  w.Bool(v.has_value());
  if (v.has_value()) {
    w.Bool(*v);
  }
}

inline std::optional<bool> ReadOptBool(BinReader& r) noexcept {
  if (!r.Bool()) {
    return std::nullopt;
  }
  return r.Bool();
}

inline void WriteOptI64(BinWriter& w, const std::optional<int64_t>& v) {
  w.Bool(v.has_value());
  if (v.has_value()) {
    w.I64(*v);
  }
}

inline std::optional<int64_t> ReadOptI64(BinReader& r) noexcept {
  if (!r.Bool()) {
    return std::nullopt;
  }
  return r.I64();
}

inline void WriteOptF64(BinWriter& w, const std::optional<double>& v) {
  w.Bool(v.has_value());
  if (v.has_value()) {
    w.F64(*v);
  }
}

inline std::optional<double> ReadOptF64(BinReader& r) noexcept {
  if (!r.Bool()) {
    return std::nullopt;
  }
  return r.F64();
}

inline void WriteOptStr(BinWriter& w, const std::optional<std::string>& v) {
  w.Bool(v.has_value());
  if (v.has_value()) {
    w.Str(*v);
  }
}

inline std::optional<std::string> ReadOptStr(BinReader& r) {
  if (!r.Bool()) {
    return std::nullopt;
  }
  return r.Str();
}

inline void WriteOptLogic(BinWriter& w, const std::optional<Logic4>& v) {
  w.Bool(v.has_value());
  if (v.has_value()) {
    w.Logic(*v);
  }
}

inline std::optional<Logic4> ReadOptLogic(BinReader& r) {
  if (!r.Bool()) {
    return std::nullopt;
  }
  return r.Logic();
}

template <typename MapT, typename WriteValFn>
void WriteSortedMap(BinWriter& w, const MapT& m, WriteValFn&& write_val) {
  std::vector<const typename MapT::value_type*> entries;
  entries.reserve(m.size());
  for (const auto& kv : m) {
    entries.push_back(&kv);
  }
  std::sort(entries.begin(), entries.end(),
            [](const auto* a, const auto* b) { return a->first < b->first; });
  w.U32(static_cast<uint32_t>(entries.size()));
  for (const auto* kv : entries) {
    w.Str(kv->first);
    write_val(kv->second);
  }
}

inline void WriteClassFieldDims(BinWriter& w, const std::vector<ir::ClassFieldDim>& dims) {
  w.U32(static_cast<uint32_t>(dims.size()));
  for (const ir::ClassFieldDim& d : dims) {
    w.U8(static_cast<uint8_t>(d.kind));
    w.U32(d.fixed_size);
    w.I64(d.fixed_lo);
    w.Bool(d.fixed_descending);
    w.U32(d.queue_capacity);
    w.Bool(d.key_is_string);
    w.U32(d.key_width);
    w.Bool(d.key_signed);
    w.U32(d.key_class_id.raw);
    WriteOptU32(w, d.key_enum_id);
  }
}

inline Status ReadClassFieldDims(BinReader& r, std::vector<ir::ClassFieldDim>& out,
                                 size_t max_elems, const char* err_msg) {
  SVPP_ASSIGN_OR_RETURN(const uint32_t n, ReadCount(r, max_elems, err_msg));
  out.reserve(n);
  for (uint32_t i = 0; i < n && r.ok; ++i) {
    ir::ClassFieldDim d;
    d.kind = ReadEnum<ir::HvlKind, kMaxHvlKind>(r);
    d.fixed_size = r.U32();
    d.fixed_lo = r.I64();
    d.fixed_descending = r.Bool();
    d.queue_capacity = r.U32();
    d.key_is_string = r.Bool();
    d.key_width = r.U32();
    d.key_signed = r.Bool();
    d.key_class_id = ClassId(r.U32());
    d.key_enum_id = ReadOptU32(r);
    out.push_back(d);
  }
  return OkStatus();
}

// Expression & Lvalue codecs (`ir_cache_expr_codec.cpp`, `ir_cache_hvl_expr_codec.cpp`)
Status WriteSliceTarget(BinWriter& w, const ir::OptionalBox<ir::BitSliceTarget>& sl);
Result<ir::OptionalBox<ir::BitSliceTarget>> ReadSliceTarget(BinReader& r);
Status WriteLvalue(BinWriter& w, const ir::IrLvalue& lv);
Result<ir::IrLvalue> ReadLvalue(BinReader& r);
Status WriteHvlLvalue(BinWriter& w, const ir::IrLvalue& lv);
Result<ir::IrLvalue> ReadHvlLvalue(BinReader& r, ir::IrLvalue lv, uint8_t tag);
Status WriteExpr(BinWriter& w, const ir::IrExpr* expr);
Result<ir::IrExprPtr> ReadExpr(BinReader& r);
Status WriteHvlExpr(BinWriter& w, const ir::IrExpr& expr);
Result<ir::IrExprPtr> ReadHvlExpr(BinReader& r, ir::IrExprPtr e, uint8_t tag);
Status WriteRandomizeExprPayload(BinWriter& w, const ir::RandomizeIrExpr& n);
Result<ir::RandomizeIrExpr> ReadRandomizeExprPayload(BinReader& r);
Status WriteFormatPrintInfo(BinWriter& w, const ir::FormatPrintInfo* fp);
Result<std::unique_ptr<ir::FormatPrintInfo>> ReadFormatPrintInfo(BinReader& r);

// Statement, Sensitivity, Subprogram & Gate codecs (`ir_cache_stmt_codec.cpp`,
// `ir_cache_hvl_stmt_codec.cpp`)
Status WriteSensitivity(BinWriter& w, const ir::Sensitivity& s);
Result<ir::Sensitivity> ReadSensitivity(BinReader& r);
Status WriteStmt(BinWriter& w, const ir::IrStmt* stmt);
Result<ir::IrStmtPtr> ReadStmt(BinReader& r);
Status WriteHvlStmt(BinWriter& w, const ir::IrStmt& stmt);
Result<ir::IrStmtPtr> ReadHvlStmt(BinReader& r, ir::IrStmtPtr st, uint8_t tag);
Status WriteGateSpec(BinWriter& w, const std::optional<ir::GateEvalSpec>& spec);
Result<std::optional<ir::GateEvalSpec>> ReadGateSpec(BinReader& r);
Status WriteSubprogram(BinWriter& w, const ir::SimSubprogram& sub);
Result<ir::SimSubprogram> ReadSubprogram(BinReader& r);
Status WriteProcessTemplate(BinWriter& w, const ir::ProcessTemplate& tmpl);
Result<ir::ProcessTemplate> ReadProcessTemplate(BinReader& r);
Status WriteProcess(BinWriter& w, const ir::SimProcess& p);
Result<ir::SimProcess> ReadProcess(BinReader& r);
Status ValidateDeserializedTemplateSlots(const ir::SimDesign& d);
Status WriteIrCacheFileAtomic(const std::filesystem::path& path, std::span<const uint8_t> header,
                              std::span<const uint8_t> payload);

// Signal, Local, Enum, Class & Clocking codecs (`ir_cache_crv_class_codec.cpp`)
using SharedStructFields = std::shared_ptr<const std::vector<ir::StructFieldInfo>>;
std::vector<ir::OptionalU32> WriteStructFieldLayouts(BinWriter& w,
                                                     std::span<const ir::SimSignal> signals);
Result<std::vector<SharedStructFields>> ReadStructFieldLayouts(BinReader& r);
void WriteSignal(BinWriter& w, const ir::SimSignal& s, ir::OptionalU32 struct_layout_idx);
Result<ir::SimSignal> ReadSignal(BinReader& r, std::span<const SharedStructFields> struct_layouts);
void WriteLocalMeta(BinWriter& w, const ir::LocalSlotMeta& lm);
Result<ir::LocalSlotMeta> ReadLocalMeta(BinReader& r);
void WriteEnumDef(BinWriter& w, const ir::SimEnumDef& e);
Result<ir::SimEnumDef> ReadEnumDef(BinReader& r);
void WriteClassDef(BinWriter& w, const ir::SimClassDef& c);
Result<ir::SimClassDef> ReadClassDef(BinReader& r);
Status WriteClockingBlock(BinWriter& w, const ir::SimClockingBlock& cb);
Result<ir::SimClockingBlock> ReadClockingBlock(BinReader& r);

// CRV constraint codecs (`ir_cache_crv_codec.cpp`)
void WriteRandFieldDecl(BinWriter& w, const ir::RandFieldDecl& f);
ir::RandFieldDecl ReadRandFieldDecl(BinReader& r);
Status WriteConstraintBlock(BinWriter& w, const ir::ConstraintBlockIR& blk);
Result<ir::ConstraintBlockIR> ReadConstraintBlock(BinReader& r);
Status WriteConstraintClass(BinWriter& w, const ir::ConstraintClassIR& cc);
Result<ir::ConstraintClassIR> ReadConstraintClass(BinReader& r);

// Covergroup & Concurrent SVA codecs (`ir_cache_sva_cov_codec.cpp`)
Status WriteCovergroup(BinWriter& w, const ir::SimCovergroup& cg);
Result<ir::SimCovergroup> ReadCovergroup(BinReader& r);
Status WriteConcurrentAssert(BinWriter& w, const ir::SimConcurrentAssert& a);
Result<ir::SimConcurrentAssert> ReadConcurrentAssert(BinReader& r);

// GLS Timing & Gate/Switch codecs & validation (`ir_cache_gls_gateswitch_codec.cpp`)
Status WriteGlsTiming(BinWriter& w, const ir::GlsTimingIR& gls);
Result<ir::GlsTimingIR> ReadGlsTiming(BinReader& r);
Status WriteGateSwitch(BinWriter& w, const ir::GateSwitchIR& gs);
Result<ir::GateSwitchIR> ReadGateSwitch(BinReader& r);
Status ValidateDeserializedGlsAndGateSwitch(const ir::SimDesign& d);

}  // namespace svpp::sim::ir_cache_detail
