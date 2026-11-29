// =============================================================================
// svpp/base/logic4.hpp — Planar IEEE 1800-2023 4-State Logic Vectors (`Logic4`)
// =============================================================================
//
// HOW THIS MODULE WORKS
// ---------------------
// IEEE 1800-2023 §6.3.1 defines 4-state logic values `{0, 1, X, Z}`.
// `svl` stores every bit vector in two contiguous `uint32_t` planes:
//
//     Bit4  | val | xz | IEEE meaning
//     ------+-----+----+------------------------
//     Zero  |  0  |  0 | Known logic 0
//     One   |  1  |  0 | Known logic 1
//     X     |  0  |  1 | Unknown / contention
//     Z     |  1  |  1 | High-impedance undriven
//
// Why this exact encoding matters:
//   * Testing whether a 32-bit word is fully known is ONE instruction: `xz == 0`.
//   * Testing for any `X` bit is `(~val & xz) != 0`; any `Z` bit is `(val & xz) != 0`.
//   * Converting to IEEE 1800 `svLogicVecVal` (DPI-C) or SystemC `sc_lv` (`m_data`, `m_ctrl`)
//     is a single word XOR: `aval = val ^ xz`, `bval = xz`.
//   * Multi-driver `wire`/`tri` resolution operates 32 bits in parallel using
//     pure branchless bitwise boolean algebra (`ResolveTri`).
// =============================================================================

#pragma once

#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace svpp {

/// Single IEEE 1800-2023 4-state logic value.
enum class Bit4 : uint8_t {
  kZero = 0,  ///< (val=0, xz=0)
  kOne = 1,   ///< (val=1, xz=0)
  kX = 2,     ///< (val=0, xz=1)
  kZ = 3,     ///< (val=1, xz=1)
};

/// Net resolution kind for multi-driver IEEE 1800-2023 §6.6 nets.
enum class NetKind : uint8_t {
  kVar,   ///< Procedural variable (`logic`/`reg`/`bit`) — last writer wins.
  kWire,  ///< Standard resolved net (`wire`/`tri`) — undriven resolves to `Z`.
  kTri0,  ///< Resistive pulldown net (`tri0`) — undriven resolves to `0`.
  kTri1,  ///< Resistive pullup net (`tri1`) — undriven resolves to `1`.
};

/// Number of 32-bit planar words required to represent `width` bits (minimum 1).
[[nodiscard]] constexpr size_t WordCount(uint32_t width) noexcept {
  const uint64_t w = width == 0 ? 1ULL : static_cast<uint64_t>(width);
  return static_cast<size_t>((w + 31ULL) / 32ULL);
}

/// Bitmask clearing unused high bits in the top 32-bit word for `width`.
[[nodiscard]] constexpr uint32_t TopWordMask(uint32_t width) noexcept {
  if (width == 0) {
    return 1u;
  }
  const uint32_t rem = width % 32u;
  return rem == 0 ? 0xFFFF'FFFFu : ((1u << rem) - 1u);
}

/// Converts a single `Bit4` to lowercase SV/VCD character (`'0'`, `'1'`, `'x'`, `'z'`).
[[nodiscard]] constexpr char Bit4ToChar(Bit4 b) noexcept {
  switch (b) {
    case Bit4::kZero:
      return '0';
    case Bit4::kOne:
      return '1';
    case Bit4::kX:
      return 'x';
    case Bit4::kZ:
      return 'z';
  }
  return 'x';
}

/// Parses a VCD/FST/SV logic character into `Bit4`.
[[nodiscard]] constexpr std::optional<Bit4> Bit4FromChar(char ch) noexcept {
  switch (ch) {
    case '0':
    case 'l':
    case 'L':
      return Bit4::kZero;
    case '1':
    case 'h':
    case 'H':
      return Bit4::kOne;
    case 'x':
    case 'X':
    case 'u':
    case 'U':
    case 'w':
    case 'W':
    case '?':
      return Bit4::kX;
    case 'z':
    case 'Z':
      return Bit4::kZ;
    default:
      return std::nullopt;
  }
}

/// Owned arbitrary-width planar 4-state logic vector.
class Logic4 {
 public:
  Logic4() : Logic4(1, false) {}
  explicit Logic4(uint32_t width, bool is_signed = false);

  [[nodiscard]] static Logic4 Zero(uint32_t width, bool is_signed = false);
  [[nodiscard]] static Logic4 AllX(uint32_t width, bool is_signed = false);
  [[nodiscard]] static Logic4 AllZ(uint32_t width, bool is_signed = false);
  [[nodiscard]] static Logic4 FromU64(uint32_t width, uint64_t value, bool is_signed = false);
  [[nodiscard]] static Logic4 FromI64(uint32_t width, int64_t value, bool is_signed = true);
  [[nodiscard]] static Logic4 FromPlanes(uint32_t width, bool is_signed,
                                         std::vector<uint32_t> val_words,
                                         std::vector<uint32_t> xz_words);

  /// Parses SystemVerilog literals (`"4'b101x"`, `"8'ha5"`, `"'x"`, `"42"`, `"0xff"`).
  [[nodiscard]] static std::optional<Logic4> ParseSvLiteral(std::string_view raw);

  [[nodiscard]] uint32_t Width() const noexcept { return width_; }
  [[nodiscard]] bool IsSigned() const noexcept { return signed_; }
  [[nodiscard]] std::span<const uint32_t> ValWords() const noexcept { return val_words_; }
  [[nodiscard]] std::span<const uint32_t> XzWords() const noexcept { return xz_words_; }

  [[nodiscard]] Bit4 Bit(uint32_t index) const noexcept;
  void SetBit(uint32_t index, Bit4 bit) noexcept;

  /// True when every bit is known (`0` or `1`, i.e. all `xz_words == 0`).
  [[nodiscard]] bool IsKnown() const noexcept;
  /// True when any bit is `X` (`(~val & xz) != 0`).
  [[nodiscard]] bool HasX() const noexcept;
  /// True when any bit is `Z` (`(val & xz) != 0`).
  [[nodiscard]] bool HasZ() const noexcept;
  /// True when any bit is `X` or `Z`.
  [[nodiscard]] bool HasUnknown() const noexcept { return !IsKnown(); }

  /// Returns `u64` value if fully known and `width <= 64`, otherwise `std::nullopt`.
  [[nodiscard]] std::optional<uint64_t> ToU64() const noexcept;
  /// IEEE 1800-2023 §6.11 2-state coercion (`X`/`Z` -> `0`).
  [[nodiscard]] Logic4 ToTwoState() const;
  /// Resizes to `new_width` bits (sign-extending if both source and target are signed).
  [[nodiscard]] Logic4 Resize(uint32_t new_width, bool target_signed) const;
  /// IEEE 1800-2023 truthiness: true iff any bit is a known `1`.
  [[nodiscard]] bool IsTrue() const noexcept;

  // IEEE 1800-2023 §11 bitwise & arithmetic operators.
  [[nodiscard]] Logic4 BitNot() const;
  [[nodiscard]] Logic4 BitAnd(const Logic4& rhs) const;
  [[nodiscard]] Logic4 BitOr(const Logic4& rhs) const;
  [[nodiscard]] Logic4 BitXor(const Logic4& rhs) const;
  [[nodiscard]] Logic4 Add(const Logic4& rhs) const;
  [[nodiscard]] Logic4 Sub(const Logic4& rhs) const;
  [[nodiscard]] Logic4 Shl(uint32_t shift) const;
  [[nodiscard]] Logic4 Shr(uint32_t shift) const;

  /// IEEE 1800-2023 §6.6 word-parallel multi-driver net resolution.
  [[nodiscard]] static Logic4 ResolveTri(std::span<const Logic4> drivers, uint32_t width,
                                         NetKind net_kind);

  /// Formats compact SV notation (e.g. `"8'ha5"`, `"4'b101x"`, `"1'bz"`).
  [[nodiscard]] std::string FormatCompactSv() const;
  /// Formats minimal MSB-first VCD bit string per IEEE 1364-2005 §18.2.1.
  [[nodiscard]] std::string ToVcdBits() const;

  bool operator==(const Logic4& rhs) const noexcept;

 private:
  void MaskTop() noexcept;

  uint32_t width_ = 1;
  bool signed_ = false;
  std::vector<uint32_t> val_words_;
  std::vector<uint32_t> xz_words_;
};

}  // namespace svpp
